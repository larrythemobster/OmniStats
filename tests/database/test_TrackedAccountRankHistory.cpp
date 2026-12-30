#include <gtest/gtest.h>
#include "TempDirectory.hpp"
#include "RatingSchemaFixture.hpp"
#include "../TestWait.hpp"
#include <sqlite3.h>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/accounts/TrackedAccounts.hpp"
#include "core/accounts/AccountManager.hpp"
#include "database/DatabaseManager.hpp"
#include "database/repository/Migrations.hpp"
#include "database/repository/MatchRatingAttributions.hpp"
#include "database/repository/TrackedAccountsRepository.hpp"
#include "database/sqlite/Connection.hpp"

namespace {
    constexpr const char* kIdA = "Steam|76561198000000001";
    constexpr const char* kIdB = "Steam|76561198000000002";
    constexpr const char* kIdC = "Epic|0123456789abcdef0123456789abcdef";

    TrackedAccounts::PlaylistRank Rank(const char* playlist, int mmr, int64_t when,
                                       const char* source = "Tracker") {
        TrackedAccounts::PlaylistRank r;
        r.playlistKey = playlist;
        r.mmr = mmr;
        r.rankTier = "Champion II";
        r.matchesPlayed = 20;
        r.source = source;
        r.fetchedAtUnix = when;
        return r;
    }

    bool Add(DatabaseManager& db, const char* id) {
        const auto identity = TrackedAccounts::FromPrimaryId(id);
        return identity && db.RegisterTrackedAccount(
                               TrackedAccounts::MakeRecord(*identity, "test", "test", TrackedAccounts::DiscoverySource::Manual)) == TrackedAccountInsertResult::Inserted;
    }
    int Count(sqlite3* db) {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM TrackedAccountRankObservations;", -1, &stmt, nullptr) != SQLITE_OK) return -1;
        int result = sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : -1;
        sqlite3_finalize(stmt);
        return result;
    }
    void Cleanup(const std::string& base) {
        std::error_code ec;
        std::filesystem::remove(base, ec);
        std::filesystem::remove(base + "-wal", ec);
        std::filesystem::remove(base + "-shm", ec);
        std::filesystem::remove(base + ".bak-v8", ec);
    }
}

TEST(TrackedAccountRankHistory, RecordsOnlyValidSuccessfulSnapshotsWithoutPollingDuplicates) {
    auto db = DatabaseManager();
    ASSERT_TRUE(db.Initialize(":memory:"));
    EXPECT_EQ(db.GetSchemaVersion(), database::repository::Migrations::LatestVersion());
    ASSERT_TRUE(Add(db, kIdA));

    const auto base = Rank("2v2", 1210, 1710000000);
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {base}, 1710000000));
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("2v2", 1210, 1710000005)}, 1710000005));
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("2v2", 1217, 1710000020)}, 1710000020));
    // Clearing the latest snapshot or a failed refresh must not become a new observation.
    auto missing = Rank("1v1", 500, 1710000021);
    missing.mmr = std::nullopt;
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {missing}, 1710000021));
    ASSERT_TRUE(db.UpdateTrackedAccountRefreshAttempt(kIdA, 1710000022));
    EXPECT_EQ(Count(db.GetRawDb()), 2);
    const auto result = db.GetTrackedAccountRankHistory({kIdA}, "2v2");
    ASSERT_EQ(result.size(), 1u);
    ASSERT_EQ(result[0].observations.size(), 2u);
    EXPECT_EQ(result[0].observations[0].mmr, 1210);
    EXPECT_EQ(result[0].observations[1].mmr, 1217);
    EXPECT_EQ(result[0].observations[1].source, "Tracker");
    EXPECT_EQ(result[0].highestObservedMmr, std::optional<int>{1217});
    EXPECT_EQ(result[0].totalObservations, 2);
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("2v2", 1217, 1710030000)}, 1710030000));
    EXPECT_EQ(Count(db.GetRawDb()), 3); // unchanged rank re-confirmed after 6 hours
}

TEST(TrackedAccountRankHistory, FiltersPlaylistsAccountsAndDatesWithoutInventingHistory) {
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    ASSERT_TRUE(Add(db, kIdA));
    ASSERT_TRUE(Add(db, kIdB));
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("1v1", 720, 1710000100), Rank("2v2", 1320, 1710000100)}, 1710000100));
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdB, {Rank("2v2", 1555, 1710000200)}, 1710000200));
    auto first = db.GetTrackedAccountRankHistory({kIdA, kIdB, kIdA}, "2v2", 1710000150);
    ASSERT_EQ(first.size(), 2u);
    EXPECT_TRUE(first[0].observations.empty());
    EXPECT_EQ(first[0].highestObservedMmr, std::optional<int>{1320});
    ASSERT_EQ(first[1].observations.size(), 1u);
    EXPECT_EQ(first[1].observations[0].mmr, 1555);
    EXPECT_EQ(db.GetTrackedAccountRankHistory({kIdA}, "1v1")[0].observations.size(), 1u);
    EXPECT_TRUE(db.GetTrackedAccountRankHistory({kIdA}, "not-a-playlist").empty());
    EXPECT_TRUE(db.GetTrackedAccountRankHistory({kIdC}, "2v2")[0].observations.empty());
}

TEST(TrackedAccountRankHistory, DeleteCascadeAndLateObservationDoesNotRegressCurrentRank) {
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    ASSERT_TRUE(Add(db, kIdA));
    ASSERT_TRUE(Add(db, kIdB));
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("2v2", 1500, 1710000500)}, 1710000500));
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("2v2", 1400, 1710000100)}, 1710000100));
    auto latest = db.GetTrackedAccountRanks(kIdA);
    ASSERT_TRUE(latest.at("2v2").mmr);
    EXPECT_EQ(*latest.at("2v2").mmr, 1500);
    auto history = db.GetTrackedAccountRankHistory({kIdA}, "2v2");
    ASSERT_EQ(history[0].observations.size(), 2u);
    EXPECT_EQ(history[0].observations[0].mmr, 1400);
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdB, {Rank("2v2", 1590, 1710000600)}, 1710000600));
    ASSERT_TRUE(db.DeleteTrackedAccount(kIdA));
    EXPECT_EQ(Count(db.GetRawDb()), 1);
    ASSERT_TRUE(db.DeleteTrackedAccount(kIdB));
    EXPECT_EQ(Count(db.GetRawDb()), 0);
}

TEST(TrackedAccountRankHistory, DownsamplingPreservesRealEndpointsAndAllTimePeak) {
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    ASSERT_TRUE(Add(db, kIdA));
    for (int i = 0; i < 750; ++i) {
        // Each successful refresh records a changed, observed MMR value.
        ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("3v3", 800 + i, 1710000000 + i * 400)}, 1710000000 + i * 400));
    }
    const auto result = db.GetTrackedAccountRankHistory({kIdA}, "3v3");
    ASSERT_EQ(result.size(), 1u);
    EXPECT_EQ(result[0].totalObservations, 750);
    EXPECT_LE(result[0].observations.size(), 242u);
    ASSERT_GE(result[0].observations.size(), 2u);
    EXPECT_EQ(result[0].observations.front().mmr, 800);
    EXPECT_EQ(result[0].observations.back().mmr, 1549);
    EXPECT_EQ(result[0].highestObservedMmr, std::optional<int>{1549});

    database::sqlite::Connection conn(db.GetRawDb(), false);
    const auto samples = database::repository::TrackedAccountsRepository::LoadRatingObservations(conn, kIdA, "3v3", 1710000400);
    ASSERT_EQ(samples.size(), 749u);
    for (int i = 1; i < 750; ++i) {
        EXPECT_EQ(samples[i - 1].mmr, 800 + i);
        EXPECT_EQ(samples[i - 1].observedAtUnix, 1710000000 + i * 400);
    }
}

TEST(TrackedAccountRankHistory, RatingObservationsKeepCountAdvancesButNotRepeatedPolls) {
    using database::repository::TrackedAccountsRepository;
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    ASSERT_TRUE(Add(db, kIdA));
    ASSERT_TRUE(Add(db, kIdB));
    database::sqlite::Connection conn(db.GetRawDb(), false);
    auto rank = Rank("2v2", 1170, 100, "OmniStats API");
    rank.matchesPlayed = 0;
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {rank}, 120));
    rank.matchesPlayed = 2;
    rank.fetchedAtUnix = 200;
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {rank}, 220));
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {rank}, 230));
    rank.fetchedAtUnix = 240;
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {rank}, 250));
    EXPECT_EQ(Count(db.GetRawDb()), 2);
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("1v1", 1300, 130)}, 140));
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdB, {Rank("2v2", 1500, 140)}, 150));

    auto samples = TrackedAccountsRepository::LoadRatingObservations(conn, kIdA, "2v2", 0);
    ASSERT_EQ(samples.size(), 2u);
    EXPECT_EQ(samples[0].matchesPlayed, 0);
    EXPECT_EQ(samples[0].observedAtUnix, 100);
    EXPECT_EQ(samples[1].primaryId, kIdA);
    EXPECT_EQ(samples[1].playlistKey, "2v2");
    EXPECT_EQ(samples[1].source, "OmniStats API");
    EXPECT_EQ(samples[1].mmr, 1170);
    EXPECT_EQ(samples[1].matchesPlayed, 2);
    EXPECT_EQ(samples[1].observedAtUnix, 200);
    EXPECT_TRUE(TrackedAccountsRepository::LoadRatingObservations(conn, kIdA, "2v2", 201).empty());
}

TEST(TrackedAccountRankHistory, RatingObservationsRetainAnOlderSnapshotOnlyCountBeforeRefresh) {
    using database::repository::TrackedAccountsRepository;
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    ASSERT_TRUE(Add(db, kIdC));
    database::sqlite::Connection conn(db.GetRawDb(), false);
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdC, {Rank("2v2", 1150, 100)}, 100));
    // Simulate an older client that updated only the snapshot when the count changed.
    conn.Execute("UPDATE TrackedAccountRanks SET matches_played=22, fetched_at=200;");
    auto samples = TrackedAccountsRepository::LoadRatingObservations(conn, kIdC, "2v2", 100);
    ASSERT_EQ(samples.size(), 2u);
    EXPECT_EQ(samples[1].matchesPlayed, 22);
    EXPECT_EQ(samples[1].observedAtUnix, 200);

    auto next = Rank("2v2", 1160, 0);
    next.matchesPlayed = 23;
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdC, {next}, 300));
    samples = TrackedAccountsRepository::LoadRatingObservations(conn, kIdC, "2v2", 200);
    ASSERT_EQ(samples.size(), 2u);
    EXPECT_EQ(samples[0].observedAtUnix, 200);
    EXPECT_EQ(samples[0].matchesPlayed, 22);
    EXPECT_EQ(samples[1].observedAtUnix, 300);
    EXPECT_EQ(samples[1].matchesPlayed, 23);
    EXPECT_EQ(samples[1].source, "Tracker");
}

TEST(TrackedAccountRankHistory, RatingObservationsExcludeUndatedUnverifiedAndConflictingSamples) {
    using database::repository::TrackedAccountsRepository;
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    ASSERT_TRUE(Add(db, kIdA));
    database::sqlite::Connection conn(db.GetRawDb(), false);
    const auto load = [&] { return TrackedAccountsRepository::LoadRatingObservations(conn, kIdA, "2v2", 0); };
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("2v2", 1000, 0)}, 0));
    ASSERT_TRUE(load().empty());
    auto sparse = Rank("2v2", 1100, 100);
    sparse.matchesPlayed.reset();
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {sparse}, 100));
    sparse.fetchedAtUnix = 101;
    sparse.matchesPlayed = -1;
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {sparse}, 101));
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("2v2", 1105, 102, "OmniStats history")}, 102));
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("2v2", 1110, 103), Rank("2v2", 1111, 103)}, 103));
    auto conflicting = Rank("2v2", 1120, 104);
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {conflicting}, 104));
    conflicting.matchesPlayed = 21;
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {conflicting}, 105));
    EXPECT_TRUE(load().empty());
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("2v2", 1130, 106)}, 106));
    const auto samples = load();
    ASSERT_EQ(samples.size(), 1u);
    EXPECT_EQ(samples[0].mmr, 1130);
}

TEST(TrackedAccountRankHistory, VersionEightUpgradeSeedsOnlyActualFetchedSnapshotsAndSurvivesRestart) {
    TempDirectory tempDir;
    const std::string path = (tempDir.path / "test_rank_history_upgrade.db").string();
    Cleanup(path);
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        ASSERT_TRUE(Add(db, kIdA));
        ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("2v2", 1313, 1710001234)}, 1710001234));
        ASSERT_EQ(RemoveRatingSchemaForLegacyFixture(db.GetRawDb()), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(db.GetRawDb(),
                               "DROP TABLE TrackedAccountRankObservations; PRAGMA user_version=8;",
                               nullptr, nullptr, nullptr),
                  SQLITE_OK);
    }
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        EXPECT_EQ(db.GetSchemaVersion(), database::repository::Migrations::LatestVersion());
        auto history = db.GetTrackedAccountRankHistory({kIdA}, "2v2");
        ASSERT_EQ(history.size(), 1u);
        ASSERT_EQ(history[0].observations.size(), 1u);
        EXPECT_EQ(history[0].observations[0].mmr, 1313);
        EXPECT_EQ(history[0].observations[0].observedAtUnix, 1710001234);
        EXPECT_EQ(db.GetTrackedAccountRanks(kIdA).at("2v2").mmr, std::optional<int>{1313});
        ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("2v2", 1320, 1710004000)}, 1710004000));
    }
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        const auto history = db.GetTrackedAccountRankHistory({kIdA}, "2v2");
        ASSERT_EQ(history.size(), 1u);
        ASSERT_EQ(history[0].observations.size(), 2u);
        EXPECT_EQ(history[0].observations[1].mmr, 1320);
    }
    Cleanup(path);
}

TEST(TrackedAccountRankHistory, AsyncAccountHistoryQueryKeepsDataOffTheRenderPath) {
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    ASSERT_TRUE(Add(*db, kIdA));
    ASSERT_TRUE(Add(*db, kIdB));
    ASSERT_TRUE(db->SaveTrackedAccountRanks(kIdA, {Rank("2v2", 1210, 1710000000)}, 1710000000));
    ASSERT_TRUE(db->SaveTrackedAccountRanks(kIdB, {Rank("2v2", 1490, 1710000100)}, 1710000100));
    auto worker = std::make_shared<WorkQueue>();
    auto service = std::make_shared<AccountManagerService>(db, nullptr, [] { return 1710000200; }, worker);
    service->Start();
    worker->Drain();
    service->RequestHistory({kIdA, kIdB}, "2v2", "all");
    worker->Drain();
    auto snap = service->GetSnapshot();
    ASSERT_TRUE(snap.history.loaded);
    EXPECT_FALSE(snap.history.loading);
    ASSERT_EQ(snap.history.series.size(), 2u);
    EXPECT_EQ(snap.history.series[0].observations[0].mmr, 1210);
    EXPECT_EQ(snap.history.series[1].observations[0].mmr, 1490);

    service->RequestHistory({kIdA}, "1v1", "all");
    worker->Drain();
    snap = service->GetSnapshot();
    ASSERT_TRUE(snap.history.loaded);
    EXPECT_EQ(snap.history.playlistKey, "1v1");
    ASSERT_EQ(snap.history.series.size(), 1u);
    EXPECT_TRUE(snap.history.series[0].observations.empty());
    service->Stop();
}

namespace {
    TrackedAccounts::RankObservation Saved(int mmr, int64_t when) {
        return {kIdA, "2v2", mmr, {}, {}, "OmniStats history", when};
    }

    class FakeHistorySource : public IRankHistorySource {
      public:
        bool available = true;
        std::optional<Histories> response = Histories{};
        std::vector<std::vector<std::string>> requests;
        std::function<void()> onFetch;

        bool Available() const override {
            return available;
        }
        std::optional<Histories> Fetch(const std::vector<std::string>& ids, const std::function<bool()>&) override {
            requests.push_back(ids);
            if (onFetch) onFetch();
            return response;
        }
    };

    std::vector<int> Ratings(const TrackedAccounts::RankHistorySeries& series) {
        std::vector<int> out;
        for (const auto& observation : series.observations)
            out.push_back(observation.mmr);
        return out;
    }
}

TEST(TrackedAccountRankHistory, MergeSavedHistoryDropsCopiesAndKeepsTheRange) {
    TrackedAccounts::RankHistorySeries series;
    series.primaryId = kIdA;
    series.observations = {Saved(1210, 10000)};
    series.highestObservedMmr = 1210;
    series.totalObservations = 2;
    const std::vector<TrackedAccounts::RankObservation> everyLocal = {Saved(1300, 2000), Saved(1210, 10000)};
    // Copies of both local readings, an old change outside the range, and two new changes.
    TrackedAccounts::MergeSavedHistory(series, everyLocal, {Saved(1300, 1995), Saved(1450, 5000), Saved(1190, 9500), Saved(1210, 9400), Saved(1230, 12000)}, 9000);
    EXPECT_EQ(Ratings(series), (std::vector<int>{1190, 1210, 1230}));
    EXPECT_EQ(series.highestObservedMmr, std::optional<int>{1450});
    EXPECT_EQ(series.totalObservations, 5);

    std::vector<TrackedAccounts::RankObservation> many;
    for (int i = 0; i < 2000; ++i)
        many.push_back(Saved(1000 + i, 20000 + i));
    TrackedAccounts::MergeSavedHistory(series, {}, many, 0);
    EXPECT_LE(series.observations.size(), 480u);
    EXPECT_EQ(series.observations.front().mmr, 1190);
    EXPECT_EQ(series.observations.back().mmr, 2999);
}

TEST(TrackedAccountRankHistory, RecoversEstimatedMatchesUsingTheOwnersSavedHistoryWithoutOpeningAChart) {
    using namespace database::repository;
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    ASSERT_TRUE(Add(*db, kIdA));
    ASSERT_TRUE(Add(*db, kIdB));
    const std::string owner = std::string(kIdA) + "|0";
    constexpr int64_t start = 1'710'000'000;
    ASSERT_TRUE(db->UpdateTrackedAccountLastSeen(kIdA, {}, start));
    ASSERT_TRUE(db->UpdateTrackedAccountLastSeen(kIdB, {}, start));
    const auto measured = [](int mmr, int count, int64_t at) {
        return RatingSide{RatingSideState::Observed, mmr,
                          RatingEvidence{.source = "ServerA", .receivedAtMs = at, .count = count, .scope = "11", .effectiveFromMs = at, .effectiveToMs = at}};
    };
    const RatingSide estimate{RatingSideState::Estimated, 1169};
    for (int i = 1; i <= 2; ++i) {
        MatchSaveSnapshot match;
        match.myPrimaryId = owner;
        match.matchGuid = "history-" + std::to_string(i);
        match.ratingCapture = MatchRatingCapture{"history", i};
        match.playlistId = 11;
        match.arenaName = "DFH Stadium";
        match.endedAtUnixMs = (start + i * 400) * 1000;
        match.durationSeconds = 300;
        match.validResult = true;
        match.winnerTeam = match.myTeam = 0;
        match.score[0] = 1;
        match.roster[owner] = PlayerData{.primaryId = owner, .team = 0, .playlists = {{"2v2", i == 1 ? 1160 : 1170}}};
        match.localRating = MatchRatingAttribution{
            .ratingKey = "2v2", .segment = "history:1", .ordinal = i, .coverage = RatingCoverage::Covered, .pre = i == 1 ? measured(1160, 112, start * 1000) : estimate, .post = i == 1 ? estimate : measured(1179, 114, match.endedAtUnixMs)};
        ASSERT_TRUE(db->SaveMatch(match, std::nullopt));
    }
    ASSERT_TRUE(db->HasRankHistoryEstimates(kIdA));
    auto history = std::make_shared<FakeHistorySource>();
    history->response = IRankHistorySource::Histories{{kIdA, {{"2v2", {Saved(1170, start + 411)}}}}};
    auto worker = std::make_shared<WorkQueue>();
    auto network = std::make_shared<WorkQueue>();
    AccountManagerService service(db, nullptr, [] { return start + 900; }, worker, history, network);
    service.Start();
    service.RequestRatingRecovery();
    worker->Drain();
    network->Drain();
    EXPECT_EQ(history->requests, (std::vector<std::vector<std::string>>{{kIdA}}));
    EXPECT_FALSE(db->HasRankHistoryEstimates(kIdA));
    database::sqlite::Connection raw(db->GetRawDb(), false);
    database::sqlite::Statement rows(raw, "SELECT player_row_id FROM MatchRatingAttributions ORDER BY ordinal;");
    for (int step : {10, 9}) {
        ASSERT_TRUE(rows.Step());
        const auto rating = MatchRatingAttributions::Read(raw, rows.Get<int64_t>(0));
        ASSERT_TRUE(rating);
        const auto delta = MatchRatingDelta(*rating);
        ASSERT_TRUE(delta);
        EXPECT_FALSE(delta->estimated);
        EXPECT_EQ(delta->value, step);
    }
    service.Stop();
}

TEST(TrackedAccountRankHistory, SavedHistoryJoinsLocalReadingsWithoutRefetching) {
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    ASSERT_TRUE(Add(*db, kIdA));
    ASSERT_TRUE(Add(*db, kIdB));
    ASSERT_TRUE(db->SaveTrackedAccountRanks(kIdA, {Rank("2v2", 1210, 1710000000)}, 1710000000));
    auto source = std::make_shared<FakeHistorySource>();
    source->response = IRankHistorySource::Histories{
        {kIdA, {{"2v2", {Saved(1210, 1709999998), Saved(1180, 1709900000)}}, {"1v1", {Saved(800, 1709900000)}}}}};
    int64_t now = 1710000200;
    auto worker = std::make_shared<WorkQueue>();
    auto network = std::make_shared<WorkQueue>();
    auto service = std::make_shared<AccountManagerService>(db, nullptr, [&] { return now; }, worker, source, network);
    service->Start();
    worker->Drain();

    // Local readings are already visible while the request is running.
    source->onFetch = [&] {
        worker->Drain();
        const auto snap = service->GetSnapshot();
        ASSERT_TRUE(snap.history.loaded);
        EXPECT_EQ(Ratings(snap.history.series[0]), std::vector<int>{1210});
    };
    const auto request = [&](std::vector<std::string> ids, const char* playlist, const char* window) {
        service->RequestHistory(std::move(ids), playlist, window);
        worker->Drain();
        network->Drain();
        return service->GetSnapshot().history;
    };
    auto history = request({kIdA}, "2v2", "all");
    ASSERT_EQ(history.series.size(), 1u);
    EXPECT_EQ(Ratings(history.series[0]), (std::vector<int>{1180, 1210}));
    EXPECT_EQ(history.series[0].totalObservations, 2);
    source->onFetch = {};

    EXPECT_EQ(Ratings(request({kIdA}, "2v2", "day").series[0]), std::vector<int>{1210});
    EXPECT_EQ(Ratings(request({kIdA}, "1v1", "all").series[0]), std::vector<int>{800});
    EXPECT_EQ(source->requests.size(), 1u);
    EXPECT_TRUE(Ratings(request({kIdA, kIdB}, "1v1", "all").series[1]).empty());
    ASSERT_EQ(source->requests.size(), 2u);
    EXPECT_EQ(source->requests[1], std::vector<std::string>{kIdB});

    // A failure keeps what is shown and waits before the next attempt.
    now += AccountManagerService::kSavedHistorySeconds;
    source->response = std::nullopt;
    EXPECT_EQ(Ratings(request({kIdA}, "2v2", "all").series[0]), (std::vector<int>{1180, 1210}));
    EXPECT_EQ(Ratings(request({kIdA}, "2v2", "week").series[0]), (std::vector<int>{1180, 1210}));
    EXPECT_EQ(source->requests.size(), 3u);

    // The player opted out, so the server no longer returns them.
    now += AccountManagerService::kSavedHistorySeconds;
    source->response = IRankHistorySource::Histories{};
    EXPECT_EQ(Ratings(request({kIdA}, "2v2", "all").series[0]), std::vector<int>{1210});
    service->Stop();
}

TEST(TrackedAccountRankHistory, LateSavedHistoryFollowsTheCurrentSelection) {
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    ASSERT_TRUE(Add(*db, kIdA));
    ASSERT_TRUE(Add(*db, kIdB));
    auto source = std::make_shared<FakeHistorySource>();
    source->response = IRankHistorySource::Histories{{kIdA, {{"2v2", {Saved(1180, 1709900000)}}, {"1v1", {Saved(800, 1709900000)}}}}};
    auto worker = std::make_shared<WorkQueue>();
    auto network = std::make_shared<WorkQueue>();
    auto service = std::make_shared<AccountManagerService>(db, nullptr, [] { return 1710000200; }, worker, source, network);
    service->Start();
    worker->Drain();

    source->onFetch = [&] {
        source->onFetch = {};
        service->RequestHistory({kIdA}, "1v1", "all");
        worker->Drain();
    };
    service->RequestHistory({kIdA}, "2v2", "all");
    network->Drain();
    worker->Drain();
    auto history = service->GetSnapshot().history;
    EXPECT_EQ(history.playlistKey, "1v1");
    ASSERT_EQ(history.series.size(), 1u);
    EXPECT_EQ(Ratings(history.series[0]), std::vector<int>{800});

    source->response = IRankHistorySource::Histories{{kIdB, {{"1v1", {Saved(900, 1709900000)}}}}};
    source->onFetch = [&] { service->Remove(kIdB); };
    service->RequestHistory({kIdB}, "1v1", "all");
    network->Drain();
    worker->Drain();
    EXPECT_TRUE(service->GetSnapshot().history.series.empty());

    // Signed out, or OmniStats ranks turned off.
    source->available = false;
    const size_t requests = source->requests.size();
    service->RequestHistory({kIdA}, "2v2", "all");
    network->Drain();
    worker->Drain();
    EXPECT_EQ(source->requests.size(), requests);
    EXPECT_TRUE(service->GetSnapshot().history.series[0].observations.empty());
    service->Stop();
}

TEST(TrackedAccountRankHistory, PlayerHistoryCoversUntrackedPlayersAndKeepsOnlyTheLatestRequest) {
    using State = AccountManagerService::PlayerHistory::State;
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    ASSERT_TRUE(Add(*db, kIdA));
    ASSERT_TRUE(db->SaveTrackedAccountRanks(kIdA, {Rank("2v2", 1210, 1710000000)}, 1710000000));
    auto source = std::make_shared<FakeHistorySource>();
    source->response = IRankHistorySource::Histories{{kIdA, {{"2v2", {Saved(1180, 1709900000)}}}}, {kIdB, {{"1v1", {Saved(800, 1709900000)}}}}};
    int64_t now = 1710000200;
    auto worker = std::make_shared<WorkQueue>();
    auto network = std::make_shared<WorkQueue>();
    auto service = std::make_shared<AccountManagerService>(db, nullptr, [&] { return now; }, worker, source, network);
    service->Start();
    worker->Drain();
    const auto request = [&](const char* id) {
        service->RequestPlayerHistory(id);
        network->Drain();
        worker->Drain();
        return service->GetPlayerHistory();
    };

    auto history = request(kIdB);
    EXPECT_EQ(history.state, State::Ready);
    EXPECT_EQ(history.primaryId, kIdB);
    ASSERT_EQ(history.playlists["1v1"].size(), 1u);
    request(kIdB);
    EXPECT_EQ(source->requests.size(), 1u);

    // A tracked account also uses the readings on this PC.
    history = request(kIdA);
    ASSERT_EQ(history.playlists["2v2"].size(), 2u);
    EXPECT_EQ(history.playlists["2v2"].back().mmr, 1210);

    // The player is changed while the first request runs.
    source->onFetch = [&] {
        source->onFetch = {};
        service->RequestPlayerHistory(kIdA);
    };
    history = request(kIdB);
    EXPECT_EQ(history.primaryId, kIdA);
    EXPECT_EQ(history.state, State::Ready);

    source->response = std::nullopt;
    EXPECT_EQ(request(kIdB).state, State::Failed);
    source->available = false;
    EXPECT_EQ(request(kIdB).state, State::Unavailable);
    history = request(kIdA);
    EXPECT_EQ(history.state, State::Unavailable);
    EXPECT_EQ(history.playlists["2v2"].size(), 1u);
    service->Stop();
}

TEST(SeasonDatabase, UpgradesVersionElevenWithoutLosingAccounts) {
    TempDirectory tempDir;
    const std::string path = (tempDir.path / "test_season_upgrade.db").string();
    Cleanup(path);
    std::error_code ec;
    std::filesystem::remove(path + ".bak-v11", ec);
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        ASSERT_TRUE(Add(db, kIdA));
        ASSERT_EQ(RemoveRatingSchemaForLegacyFixture(db.GetRawDb()), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(db.GetRawDb(),
                               "DROP TABLE RankedSeasonObservation; DROP TABLE TrackedAccountRewards; DROP TABLE Seasons; PRAGMA user_version=11;",
                               nullptr, nullptr, nullptr),
                  SQLITE_OK);
    }
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        EXPECT_EQ(db.GetSchemaVersion(), database::repository::Migrations::LatestVersion());
        EXPECT_TRUE(db.GetTrackedAccount(kIdA));
        EXPECT_TRUE(db.UpsertSeasons({{19, 100, 200, "official"}}));
        EXPECT_TRUE(db.SaveTrackedAccountRewards(kIdA, 19, 1, 2, 150));
    }
    Cleanup(path);
    std::filesystem::remove(path + ".bak-v11", ec);
}

TEST(SeasonDatabase, StoresSeasonsRewardsAndDetectsOnlyForwardLocalResets) {
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    ASSERT_TRUE(Add(db, kIdA));
    ASSERT_TRUE(Add(db, kIdB));
    ASSERT_TRUE(db.UpsertSeasons({{19, 100, 1000, "official"}}));
    auto& model = db.SeasonSummariesModel();
    model.Use(kIdB);
    const auto ready = [&] { return model.Read().state == database::ReadState::Ready; };
    ASSERT_TRUE(WaitForTestCondition(ready));
    const auto revision = model.Read().revision;
    ASSERT_TRUE(db.SaveTrackedAccountRewards(kIdA, 19, 4, 7, 300));
    ASSERT_TRUE(db.SaveTrackedAccountRewards(kIdA, 19, 1, 2, 200));
    ASSERT_TRUE(db.SaveTrackedAccountRewards(kIdB, 19, 2, 3, 301));
    ASSERT_TRUE(db.GetTrackedAccountRewards(kIdA, 19));
    EXPECT_EQ(db.GetTrackedAccountRewards(kIdA, 19)->level, 4);
    EXPECT_EQ(db.GetTrackedAccountRewards(kIdB, 19)->wins, 3);
    ASSERT_TRUE(db.ObserveRankedSeason(kIdA, "2v2", 90, 200));
    ASSERT_TRUE(db.ObserveRankedSeason(kIdA, "2v2", 2, 150));
    ASSERT_EQ(db.GetSeasons().size(), 1u);
    EXPECT_EQ(model.Read().revision, revision);
    ASSERT_TRUE(db.ObserveRankedSeason(kIdA, "2v2", 1, 400));
    auto seasons = db.GetSeasons();
    ASSERT_EQ(seasons.size(), 2u);
    EXPECT_EQ(seasons[0].season, 20);
    EXPECT_EQ(seasons[0].startsAt, 400);
    EXPECT_EQ(seasons[0].source, "observed");
    ASSERT_TRUE(WaitForTestCondition(ready));
    ASSERT_EQ(model.Read().value->size(), 2u);
    EXPECT_EQ(model.Read().value->front().season, seasons[0]);
    ASSERT_TRUE(db.UpsertSeasons({{20, 390, 900, "official"}}));
    ASSERT_TRUE(db.UpsertSeasons({{20, 400, 400, "observed"}}));
    EXPECT_EQ(db.GetSeasons()[0].startsAt, 390);
    ASSERT_TRUE(WaitForTestCondition(ready));
    EXPECT_EQ(model.Read().value->front().season.startsAt, 390);
    ASSERT_TRUE(db.DeleteTrackedAccount(kIdA));
    EXPECT_FALSE(db.GetTrackedAccountRewards(kIdA, 19));
}

TEST(SeasonDatabase, FileBackedReadsObserveCommittedWritesAndRejectedBatchRollsBack) {
    TempDirectory tempDir;
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize((tempDir.path / "seasons.db").string()));
    ASSERT_TRUE(Add(db, kIdA));
    ASSERT_TRUE(db.UpsertSeasons({{19, 100, 200, "official"}}));
    EXPECT_FALSE(db.UpsertSeasons({{20, 200, 300, "official"}, {21, 0, 400, "official"}}));
    const auto seasons = db.GetSeasons();
    ASSERT_EQ(seasons.size(), 1u);
    EXPECT_EQ(seasons[0].season, 19);
    ASSERT_TRUE(db.SaveTrackedAccountRewards(kIdA, 19, 3, 5, 150));
    const auto rewards = db.GetTrackedAccountRewards(kIdA, 19);
    ASSERT_TRUE(rewards);
    EXPECT_EQ(rewards->wins, 5);
    auto& model = db.SeasonSummariesModel();
    model.Use(kIdA);
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Read().state == database::ReadState::Ready; }));
    const auto summaries = model.Read().value;
    ASSERT_EQ(summaries->size(), 1u);
    EXPECT_EQ(summaries->front().season.season, 19);
}

TEST(SeasonDatabase, SummariesExcludePendingAndCasualAndKeepCalendarForEmptyAccount) {
    using database::ReadState;
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    ASSERT_TRUE(Add(db, kIdA));
    ASSERT_TRUE(db.UpsertSeasons({{19, 100, 200, "official"}, {20, 200, 500, "official"}}));
    const char* sql = R"(
            INSERT INTO Matches(id,timestamp,playlist_id,gamemode,win,result_pending) VALUES
                (1,datetime(110,'unixepoch'),11,'2v2',1,0),
                (2,datetime(210,'unixepoch'),11,'2v2',1,0),
                (3,datetime(220,'unixepoch'),11,'2v2',0,0),
                (4,datetime(230,'unixepoch'),11,'2v2',1,1),
                (5,datetime(240,'unixepoch'),2,'casual',1,0);
            INSERT INTO MatchPlayers(match_id,primary_id,mmr,mmr_estimated,is_opponent) VALUES
                (1,'Steam|76561198000000001',900,0,0),
                (2,'Steam|76561198000000001',1000,0,0),
                (3,'Steam|76561198000000001',1020,0,0),
                (4,'Steam|76561198000000001',2000,0,0),
                (5,'Steam|76561198000000001',3000,0,0);
            INSERT INTO TrackedAccountRankObservations(primary_id,playlist_key,mmr,rank_tier,observed_at)
                VALUES('Steam|76561198000000001','2v2',1030,'Champion I',225);
        )";
    ASSERT_EQ(sqlite3_exec(db.GetRawDb(), sql, nullptr, nullptr, nullptr), SQLITE_OK);
    auto& model = db.SeasonSummariesModel();
    const auto ready = [&] { return model.Read().state == ReadState::Ready; };
    model.Use(kIdA);
    ASSERT_TRUE(WaitForTestCondition(ready));
    const auto summaries = model.Read().value;
    ASSERT_EQ(summaries->size(), 2u);
    const auto& current = summaries->front();
    EXPECT_EQ(current.season.season, 20);
    EXPECT_EQ(current.wins, 1);
    EXPECT_EQ(current.losses, 1);
    EXPECT_DOUBLE_EQ(current.winRate, 0.5);
    EXPECT_EQ(current.playlists.at("2v2").mmrChange, 30);
    EXPECT_EQ(current.peakRank, "Champion I");
    EXPECT_EQ(current.peakMmr, 1030);
    EXPECT_EQ(summaries->back().wins, 1);
    EXPECT_EQ(summaries->back().playlists.at("2v2").mmrChange, 0);

    model.Use("");
    ASSERT_TRUE(WaitForTestCondition(ready));
    const auto calendar = model.Read().value;
    ASSERT_EQ(calendar->size(), 2u);
    EXPECT_EQ(calendar->front().season, current.season);
    EXPECT_EQ(calendar->back().season, summaries->back().season);
    EXPECT_EQ(calendar->front().wins, 0);
    EXPECT_EQ(calendar->front().peakMmr, 0);
}

TEST(SeasonDatabase, LegacySeasonKeepsMonitoredOnlyChangesAndZeroTotal) {
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    ASSERT_TRUE(Add(db, kIdA));
    ASSERT_TRUE(db.UpsertSeasons({{18, 100, 199, "official"}, {19, 200, 299, "official"}, {20, 300, 500, "official"}}));
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("1v1", 1000, 310)}, 310));
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("1v1", 1020, 320)}, 320));
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("2v2", 1200, 210)}, 210));

    auto& model = db.SeasonSummariesModel();
    model.Use(kIdA);
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Read().state == database::ReadState::Ready; }));
    const auto summaries = model.Read().value;
    ASSERT_EQ(summaries->size(), 3u);
    EXPECT_EQ((*summaries)[0].playlists.at("1v1").mmrChange, 20);
    EXPECT_EQ((*summaries)[0].totalMmrChange, 20);
    EXPECT_EQ((*summaries)[1].totalMmrChange, 0);
    EXPECT_TRUE((*summaries)[1].playlists.empty());
    EXPECT_EQ((*summaries)[2].totalMmrChange, 0);
}

TEST(SeasonDatabase, SqlErrorFailsTheSlotAndUseRetriesTheSameAccount) {
    using database::ReadState;
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    auto& model = db.SeasonSummariesModel();
    model.Use("");
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Read().state == ReadState::Ready; }));
    ASSERT_TRUE(model.Read().value);
    EXPECT_TRUE(model.Read().value->empty());

    ASSERT_TRUE(db.UpsertSeasons({{19, 100, 200, "official"}}));
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Read().state == ReadState::Ready; }));
    auto* raw = db.GetRawDb();
    ASSERT_EQ(sqlite3_exec(raw, "ALTER TABLE TrackedAccountRankObservations RENAME TO HiddenObservations;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    model.Use(kIdA);
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Read().state == ReadState::Failed; }));
    EXPECT_FALSE(model.Read().value);

    ASSERT_EQ(sqlite3_exec(raw, "ALTER TABLE HiddenObservations RENAME TO TrackedAccountRankObservations;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Use(kIdA).state == ReadState::Ready; }));
    ASSERT_EQ(model.Read().value->size(), 1u);
    EXPECT_EQ(model.Read().value->front().season.season, 19);
}

TEST(SeasonDatabase, RankChangesRefreshObservedAccountWithoutWatchingOtherAccounts) {
    using database::ReadState;
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    ASSERT_TRUE(db.UpsertSeasons({{19, 100, 200, "official"}}));
    auto& model = db.SeasonSummariesModel();
    model.Use(kIdA);
    const auto reachesPeak = [&](int peak) {
        return WaitForTestCondition([&] {
            const auto snapshot = model.Read();
            return snapshot.state == ReadState::Ready && snapshot.value && snapshot.value->size() == 1 &&
                   snapshot.value->front().peakMmr == peak;
        });
    };
    ASSERT_TRUE(reachesPeak(0));
    const auto revision = model.Read().revision;
    ASSERT_TRUE(Add(db, kIdB));
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdB, {Rank("2v2", 1500, 120)}, 120));
    EXPECT_EQ(model.Read().revision, revision);

    const auto identity = TrackedAccounts::FromPrimaryId(kIdA);
    ASSERT_TRUE(identity);
    auto record = TrackedAccounts::MakeRecord(*identity, "test", "test", TrackedAccounts::DiscoverySource::Manual);
    record.ranks["2v2"] = Rank("2v2", 1100, 130);
    ASSERT_EQ(db.RegisterTrackedAccount(record), TrackedAccountInsertResult::Inserted);
    ASSERT_TRUE(reachesPeak(1100));
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("2v2", 1200, 140)}, 140));
    ASSERT_TRUE(reachesPeak(1200));
    ASSERT_TRUE(db.DeleteTrackedAccount(kIdA));
    EXPECT_TRUE(reachesPeak(0));
}

TEST(SeasonDatabase, NativeBoundariesUseMatchTimeAndNeverBridgeSegmentsOrMonitoredRanks) {
    using namespace database::repository;
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    ASSERT_TRUE(Add(db, kIdA));
    ASSERT_TRUE(db.UpsertSeasons({{19, 100, 200, "official"}, {20, 200, 500, "official"}}));
    ASSERT_EQ(sqlite3_exec(db.GetRawDb(), R"(
        INSERT INTO Matches(id, timestamp, playlist_id, gamemode, win, rating_generation, rating_owner, rating_order)
        VALUES (1, datetime(150,'unixepoch'), 11, '2v2', 1, 's19', 'Steam|76561198000000001', 1),
               (2, datetime(160,'unixepoch'), 11, '2v2', 1, 's19', 'Steam|76561198000000001', 2),
               (3, datetime(260,'unixepoch'), 11, '2v2', 1, 's20', 'Steam|76561198000000001', 1),
               (4, datetime(280,'unixepoch'), 11, '2v2', 1, 's20', 'Steam|76561198000000001', 2);
        INSERT INTO MatchPlayers(id, match_id, primary_id, mmr)
        SELECT id, id, rating_owner, 9999 FROM Matches;
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    const auto observed = [](int mmr, int count, int64_t effective) {
        return RatingSide{RatingSideState::Observed, mmr,
                          RatingEvidence{"Tracker", 300000, count, "2v2", effective, effective}};
    };
    database::sqlite::Connection conn(db.GetRawDb(), false);
    MatchRatingAttributions ratings(conn);
    const auto shared = observed(1210, 21, 150000);
    ratings.Insert(1, {.ratingKey = "2v2", .segment = "open", .ordinal = 1, .coverage = RatingCoverage::Covered, .pre = observed(1200, 20, 140000), .post = shared});
    ratings.Insert(2, {.ratingKey = "2v2", .segment = "open", .ordinal = 2, .coverage = RatingCoverage::Covered, .pre = shared, .post = observed(1220, 22, 160000)});
    ratings.Insert(3, {.ratingKey = "2v2", .segment = "broken", .ordinal = 1, .coverage = RatingCoverage::ClosedGap, .pre = observed(1200, 20, 250000), .post = {RatingSideState::Estimated, 2500}});
    ratings.Insert(4, {.ratingKey = "2v2", .segment = "reset", .ordinal = 1, .coverage = RatingCoverage::Covered, .pre = observed(1100, 0, 270000), .post = observed(1110, 1, 280000)});
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("2v2", 1600, 300, "ServerA")}, 300));

    auto& model = db.SeasonSummariesModel();
    model.Use(kIdA);
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Read().state == database::ReadState::Ready; }));
    const auto summaries = model.Read().value;
    ASSERT_EQ(summaries->size(), 2u);
    EXPECT_EQ(summaries->back().peakMmr, 1220);
    EXPECT_EQ(summaries->back().playlists.at("2v2").mmrChange, 20);
    EXPECT_EQ(summaries->back().totalMmrChange, 20);
    EXPECT_EQ(summaries->front().wins, 2);
    EXPECT_EQ(summaries->front().peakMmr, 1600);
    EXPECT_FALSE(summaries->front().playlists.at("2v2").mmrChange);
    EXPECT_FALSE(summaries->front().totalMmrChange);
}

static void CheckMixedSeason(database::repository::RatingSideState postState, bool trackedPair = false) {
    using namespace database::repository;
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    ASSERT_TRUE(Add(db, kIdA));
    ASSERT_TRUE(db.UpsertSeasons({{20, 100, 500, "official"}}));
    ASSERT_EQ(sqlite3_exec(db.GetRawDb(), R"(
        INSERT INTO Matches(id,timestamp,playlist_id,gamemode,win,rating_generation,rating_owner,rating_order)
        VALUES (1,datetime(120,'unixepoch'),11,'2v2',1,NULL,NULL,NULL),
               (2,datetime(130,'unixepoch'),10,'1v1',1,NULL,NULL,NULL),
               (3,datetime(140,'unixepoch'),10,'1v1',1,NULL,NULL,NULL),
               (4,datetime(150,'unixepoch'),11,'2v2',1,'native','Steam|76561198000000001',1);
        INSERT INTO MatchPlayers(id,match_id,primary_id,mmr) VALUES
            (1,1,'Steam|76561198000000001',1400),(2,2,'Steam|76561198000000001',1000),
            (3,3,'Steam|76561198000000001',1030),(4,4,'Steam|76561198000000001',0);
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    database::sqlite::Connection conn(db.GetRawDb(), false);
    MatchRatingAttributions ratings(conn);
    ratings.Insert(4, {.ratingKey = "2v2", .segment = "native", .ordinal = 1, .coverage = RatingCoverage::Covered, .pre = {RatingSideState::Observed, 1200, RatingEvidence{"Tracker", 150000, 20, "2v2", 149000, 149000}}, .post = postState == RatingSideState::Observed ? RatingSide{RatingSideState::Observed, 1211, RatingEvidence{"Tracker", 151000, 21, "2v2", 150000, 150000}} : postState == RatingSideState::Estimated ? RatingSide{RatingSideState::Estimated, 1211}
                                                                                                                                                                                                                                                                                                                                                                                                                                : RatingSide{}});
    ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("1v1", 1040, 160), Rank("3v3", 1500, 160)}, 160));
    if (trackedPair) ASSERT_TRUE(db.SaveTrackedAccountRanks(kIdA, {Rank("3v3", 1490, 170)}, 170));

    auto& model = db.SeasonSummariesModel();
    model.Use(kIdA);
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Read().state == database::ReadState::Ready; }));
    const auto& season = model.Read().value->front();
    EXPECT_EQ(season.wins, 4);
    const int doublesChange = postState == RatingSideState::Observed ? -189 : 0;
    EXPECT_EQ(season.playlists.at("2v2").mmrChange, doublesChange);
    EXPECT_TRUE(season.playlists.at("2v2").ratingIncludesLegacy);
    EXPECT_EQ(season.playlists.at("1v1").mmrChange, 40);
    EXPECT_TRUE(season.playlists.at("1v1").ratingIncludesLegacy);
    if (trackedPair) {
        EXPECT_EQ(season.playlists.at("3v3").mmrChange, -10);
        EXPECT_FALSE(season.playlists.at("3v3").ratingIncludesLegacy);
    } else {
        EXPECT_FALSE(season.playlists.contains("3v3"));
    }
    EXPECT_EQ(season.peakMmr, 1500);
    EXPECT_EQ(season.totalMmrChange, doublesChange + 40 - (trackedPair ? 10 : 0));
    EXPECT_TRUE(season.ratingIncludesLegacy);
}

TEST(SeasonDatabase, MixedSeasonIncludesLegacyAndObservedPostsInTotal) {
    CheckMixedSeason(database::repository::RatingSideState::Observed);
}

TEST(SeasonDatabase, MixedSeasonExcludesEstimatedPosts) {
    CheckMixedSeason(database::repository::RatingSideState::Estimated);
}

TEST(SeasonDatabase, MixedSeasonExcludesUnknownPosts) {
    CheckMixedSeason(database::repository::RatingSideState::Pending);
}

TEST(SeasonDatabase, MixedSeasonIncludesTrackedOnlyPlaylistWithTwoReadings) {
    CheckMixedSeason(database::repository::RatingSideState::Observed, true);
}
