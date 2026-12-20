#include <gtest/gtest.h>
#include "../LiveMatchStoreTestAccess.hpp"
#include "../TestWait.hpp"
#include "../SessionTestState.hpp"
#include "network/api/StatsClient.hpp"
#include "core/session/SessionCore.hpp"
#include "network/DiscordManager.hpp"
#include "database/DatabaseManager.hpp"
#include "ui/UiState.hpp"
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
    auto state = std::make_shared<UiState>();
    StatsClient client(state->status, std::make_shared<SessionMailbox>());
    client.Start();
    client.Stop();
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
    void PushPresenceUpdate(const DiscordPresenceSnapshot&) override {
        pushCount++;
        if (onPush) onPush();
    }
    std::function<void()> onPush;
    std::atomic<int> pushCount{0};
};

TEST(StatsClientTest, SocketMatchEndReachesCoreAndDiscord) {
    auto state = std::make_shared<UiState>();
    using namespace std::chrono_literals;
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));

    auto discord = std::make_shared<MockDiscordManager>();

    SessionCoreThread core(state, db, discord);
    StatsClient client(state->status, core.Mailbox());

    // Setup state
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.myPrimaryId = "Steam|123";
        ms.myTeam = 0;
        ms.arenaName = "Stadium";
        ms.matchGuid = "test_guid";
        ms.inMatch = true;
        ms.roster["Steam|123"] = PlayerData{.primaryId = "Steam|123", .name = "Me", .team = 0, .mmr = 1000};
    });

    asio::io_context io;
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    asio::ip::tcp::socket peer(io);
    static constexpr std::string_view wire =
        "{\"Event\":\"MatchEnded\",\"Data\":{\"MatchGuid\":\"test_guid\",\"WinnerTeamNum\":0}}\n";
    std::promise<void> sendMatch;
    auto matchReady = sendMatch.get_future();
    acceptor.async_accept(peer, [&](const asio::error_code& error) {
        if (!error && matchReady.wait_for(3s) == std::future_status::ready) asio::write(peer, asio::buffer(wire));
    });
    std::jthread server([&] { io.run(); });
    const auto backup = Config::Read();
    Config::Update([&](ConfigData& c) {
        c.host = "127.0.0.1";
        c.port = acceptor.local_endpoint().port();
        c.onboarding_completed = true;
        c.onboarding_checklist_pending = true;
        c.onboarding_connection_verified = false;
        c.optin_summaries = false;
    },
                   false);
    std::promise<void> pushed;
    auto completed = pushed.get_future();
    discord->onPush = [&] { pushed.set_value(); };
    core.Start();
    client.Start();
    using Connection = StatsApiConfig::Connection;
    EXPECT_TRUE(WaitForTestCondition([&] { return state->status->statsApiConnection == Connection::WaitingForData; }));
    EXPECT_FALSE(Config::ReadFlag(&ConfigData::onboarding_connection_verified));
    sendMatch.set_value();
    EXPECT_EQ(completed.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(state->status->statsApiConnection.load(), Connection::Receiving);
    client.Stop();
    EXPECT_EQ(state->status->statsApiConnection.load(), Connection::Disconnected);
    EXPECT_TRUE(Config::ReadFlag(&ConfigData::onboarding_connection_verified));
    core.Stop();
    io.stop();
    Config::Update([&](ConfigData& c) { c = backup; }, false);
    EXPECT_TRUE(state->liveMatch->GetSnapshot()->matchFinalized);
}

TEST(StatsClientTest, DisconnectClearsPresenceAndStopInterruptsBackoff) {
    using namespace std::chrono_literals;
    auto state = std::make_shared<UiState>();

    auto discord = std::make_shared<MockDiscordManager>();
    SessionCoreThread core(state, nullptr, discord);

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

    StatsClient client(state->status, core.Mailbox());

    // Seed active-match state that must not leak across a socket reconnect.
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.inMatch = true;
        ms.matchGuid = "stale-disconnect-guid";
        ms.playlistId = 11;
        ms.roundEverStarted = true;
        ms.currentMatch.goals = 3;
        ms.roster["Steam|1"] = PlayerData{
            .primaryId = "Steam|1", .name = "Me", .team = 0};
    });

    core.Start();
    client.Start();
    {
        std::unique_lock lock(disconnectMutex);
        EXPECT_TRUE(disconnectCv.wait_for(lock, 2s, [&] { return discord->pushCount.load() != 0; }));
        EXPECT_FALSE(disconnectCv.wait_for(lock, 50ms, [&] { return discord->pushCount.load() > 1; }));
    }
    const auto start = std::chrono::steady_clock::now();
    client.Stop();
    core.Stop();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_LT(elapsed, 500ms);
    RecordProperty("stop_us", std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
    EXPECT_EQ(discord->pushCount.load(), 1);
    auto snap = state->liveMatch->GetSnapshot();
    EXPECT_FALSE(snap->inMatch);
    EXPECT_TRUE(snap->matchGuid.empty());
    EXPECT_EQ(snap->playlistId, -1);
    EXPECT_FALSE(snap->roundEverStarted);
    EXPECT_EQ(snap->currentMatch.goals, 0);
    EXPECT_TRUE(snap->roster.empty());

    Config::Update([backup](ConfigData& c) { c = backup; }, false);
}

namespace {
    void SeedFinishedSession(UiState& state) {
        LiveMatchStoreTestAccess::Update(*state.liveMatch, [](MatchState& match) {
            match.sessionTotals.wins = 2;
            match.sessionGamemodes["2v2"] = {2, 0, 2};
            using namespace database::repository;
            const auto side = [](int mmr, int count) {
                return RatingSide{RatingSideState::Observed, mmr, RatingEvidence{.source = "Tracker", .receivedAtMs = 1, .count = count, .scope = "11", .effectiveFromMs = 1, .effectiveToMs = 1}};
            };
            match.ratingMembers = {
                {1, "Steam|1", "first", "2v2", false,
                 MatchRatingAttribution{.ratingKey = "2v2", .segment = "segment", .ordinal = 1, .coverage = RatingCoverage::Covered, .pre = side(1200, 50), .post = side(1210, 51)}},
                {2, "Steam|1", "second", "2v2", false,
                 MatchRatingAttribution{.ratingKey = "2v2", .segment = "segment", .ordinal = 2, .coverage = RatingCoverage::Covered, .pre = side(1210, 51), .post = side(1220, 52)}},
            };
            match.SeedGraphOpening("Steam|1", "2v2", {1200, GraphOpeningSource::Profile});
            match.RecordGraphSlot("Steam|1", "2v2", "first", 1200);
            match.RecordGraphSlot("Steam|1", "2v2", "second", 1210);
            match.SelectLocalIdentity("Steam|1");
        });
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

TEST(SessionCoreLifecycle, ClosingTheGamePublishesOneClearedMatchAndNewRecap) {
    ConfigData backup = Config::Read();
    Config::Update([](ConfigData& c) {
        c.host = "not_an_ip";
        c.reset_session_on_close = true;
        c.last_primary_id.clear();
        c.show_session_recap_on_close = true;
    },
                   false);

    auto state = std::make_shared<UiState>();
    SessionCore core(*state);
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    const auto stamp = SessionTimestamp::Now();
    SeedFinishedSession(*state);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.inMatch = true;
        ms.inGoalReplay = true;
        ms.matchGuid = "disconnected-match";
        ms.lastMatchStartMs = 10;
        ms.firstCountdownOfMatchMs = 20;
        ms.lastCountdownMs = 30;
        ms.lastGoalMs = 40;
    });
    const auto before = state->liveMatch->GetSnapshot();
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

    auto effects = core.Process({TelemetryDisconnected{.rlRunning = false}, stamp});
    EffectRouter::Route(std::move(effects), db, nullptr, nullptr, nullptr, state);
    Config::Update([backup](ConfigData& c) { c = backup; }, false);

    db->StopAndDrain();
    auto snap = state->liveMatch->GetSnapshot();
    EXPECT_EQ(snap->version, before->version + 1);
    EXPECT_EQ(snap->recapSequence, 1u);
    EXPECT_FALSE(snap->inMatch);
    EXPECT_FALSE(snap->inGoalReplay);
    EXPECT_TRUE(snap->matchGuid.empty());
    EXPECT_EQ(snap->lastMatchStartMs, 0);
    EXPECT_EQ(snap->firstCountdownOfMatchMs, 0);
    EXPECT_EQ(snap->lastCountdownMs, 0);
    EXPECT_EQ(snap->lastGoalMs, 0);
    EXPECT_EQ(snap->sessionGeneration, 1u);
    EXPECT_EQ(snap->sessionTotals.wins, 0);
    EXPECT_TRUE(snap->sessionTotals.mmrChangeByPlaylist.empty());
    EXPECT_TRUE(snap->sessionGraph->accounts.empty());
    ASSERT_TRUE(lifetime.Read().value);
    EXPECT_EQ(lifetime.Read().value->ratings, std::vector<float>{1100.0f});
    ASSERT_TRUE(snap->lastSessionRecap.valid);
    EXPECT_EQ(snap->lastSessionRecap.totals.wins, 2);
    EXPECT_EQ(snap->lastSessionRecap.totals.mmrChangeByPlaylist.at("2v2"), 20);
    EXPECT_EQ(snap->lastSessionRecap.endedAtUnix, std::chrono::duration_cast<std::chrono::seconds>(stamp.wall.time_since_epoch()).count());
    const auto sessions = db->ListSessions("Steam|1", 0, 10);
    ASSERT_EQ(sessions.size(), 2u);
    EXPECT_EQ(sessions.front().ratingGeneration, snap->lastSessionRecap.ratingGeneration);
    EXPECT_EQ(sessions.front().totals.wins, 2);
    EXPECT_EQ(sessions.back().source, "backfill");
}

TEST(SessionCoreLifecycle, OnlyFiveConsecutiveErrorsResetWhileGameRuns) {
    const auto saved = Config::Read();
    Config::Update([](ConfigData& config) {
        config.reset_session_on_close = true;
        config.show_session_recap_on_close = false;
    },
                   false);
    UiState state;
    SeedFinishedSession(state);
    SessionCore core(state);
    const auto stamp = SessionTimestamp::Now();
    const auto disconnect = [&] { return core.Process({TelemetryDisconnected{}, stamp}); };
    for (int i = 0; i < 4; ++i)
        EXPECT_FALSE(disconnect().persistSession);
    core.Process({TelemetryEvents::ClockUpdatedSecondsEvent{}, stamp});
    for (int i = 0; i < 4; ++i)
        EXPECT_FALSE(disconnect().persistSession);
    EXPECT_TRUE(disconnect().persistSession);
    EXPECT_FALSE(disconnect().persistSession);
    Config::Update([&](ConfigData& config) { config = saved; }, false);
    EXPECT_EQ(state.liveMatch->GetSnapshot()->sessionGeneration, 1u);
    EXPECT_EQ(state.liveMatch->GetSnapshot()->recapSequence, 0u);
}

TEST(StatsClientTest, ClosingTheGameKeepsTheSessionWhenResetIsDisabled) {
    ConfigData backup = Config::Read();
    Config::Update([](ConfigData& c) {
        c.host = "not_an_ip";
        c.reset_session_on_close = false;
        c.last_primary_id.clear();
    },
                   false);

    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    auto discord = std::make_shared<MockDiscordManager>();
    SessionCoreThread core(state, db, discord);
    StatsClient client(state->status, core.Mailbox());
    SeedFinishedSession(*state);

    core.Start();
    client.Start();
    const bool disconnected = WaitFor([&] { return discord->pushCount.load() > 0; },
                                      std::chrono::seconds(5));
    client.Stop();
    core.Stop();
    Config::Update([backup](ConfigData& c) { c = backup; }, false);

    ASSERT_TRUE(disconnected);
    auto snap = state->liveMatch->GetSnapshot();
    EXPECT_EQ(snap->sessionGeneration, 0u);
    EXPECT_EQ(snap->sessionTotals.wins, 2);
    EXPECT_EQ(snap->sessionTotals.mmrChangeByPlaylist.at("2v2"), 20);
    const auto* series = snap->sessionGraph->FindPlaylist("2v2");
    ASSERT_NE(series, nullptr);
    EXPECT_EQ(RawGraphValues(series), (std::vector<float>{1200.0f, 1210.0f, 1220.0f}));
    EXPECT_EQ(series->OpeningMmr(), 1200);
    EXPECT_FALSE(snap->lastSessionRecap.valid);
}
