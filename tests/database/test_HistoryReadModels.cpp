#include <gtest/gtest.h>

#include "../TestWait.hpp"
#include "database/DatabaseManager.hpp"
#include "core/effects/EffectRouter.hpp"
#include "TempDirectory.hpp"
#include "database/repository/MatchRatingAttributions.hpp"
#include "database/sqlite/Connection.hpp"
#include "database/sqlite/Statement.hpp"

#include <array>
#include <future>

#include <tuple>
namespace {
    using namespace std::chrono_literals;
    using database::ReadState;

    class HistoryReadModels : public ::testing::Test {
      protected:
        void SetUp() override {
            ASSERT_TRUE(db.Initialize(":memory:"));
            ASSERT_EQ(sqlite3_exec(db.GetRawDb(), R"(
                INSERT INTO Matches (id, timestamp, arena, win, match_guid, gamemode, result_pending)
                VALUES (1, '2026-01-01 00:00:00', 'DFH Stadium', 1, 'first', '2v2', 0),
                       (2, '2026-01-02 00:00:00', 'Mannfield', 0, 'second', '2v2', 0);
                INSERT INTO MatchPlayers (match_id, primary_id, name, team, mmr, is_opponent)
                VALUES (1, 'Steam|A', 'A', 0, 1200, 0),
                       (2, 'Steam|A', 'A', 0, 1190, 0),
                       (2, 'Steam|B', 'B', 0, 1300, 0);
            )",
                                   nullptr, nullptr, nullptr),
                      SQLITE_OK);
        }

        void SeedNativePostRatings() {
            using namespace database::repository;
            ASSERT_EQ(sqlite3_exec(db.GetRawDb(), R"(
                INSERT INTO Matches(id, timestamp, match_guid, rating_generation, rating_owner, rating_order, playlist_id, gamemode, win)
                VALUES (3, '2026-01-03 00:00:00', 'observed', 'g', 'Steam|A', 1, 11, '2v2', 1),
                       (4, '2026-01-04 00:00:00', 'estimated', 'g', 'Steam|A', 2, 11, '2v2', 1),
                       (5, '2026-01-05 00:00:00', 'unknown', 'g', 'Steam|A', 3, 11, '2v2', 1);
                INSERT INTO MatchPlayers(id, match_id, primary_id, name, team, mmr)
                VALUES (10, 3, 'Steam|A', 'A', 0, 9999),
                       (11, 4, 'Steam|A', 'A', 0, 9999),
                       (12, 5, 'Steam|A', 'A', 0, 9999);
            )",
                                   nullptr, nullptr, nullptr),
                      SQLITE_OK);
            const auto observed = [](int mmr, int count, int64_t time) {
                return RatingSide{RatingSideState::Observed, mmr, RatingEvidence{"Tracker", time, count, "2v2", time, time}};
            };
            const auto shared = observed(1230, 21, 1'767'398'400'000);
            database::sqlite::Connection conn(db.GetRawDb(), false);
            MatchRatingAttributions ratings(conn);
            ratings.Insert(10, {.ratingKey = "2v2", .segment = "s", .ordinal = 1, .coverage = RatingCoverage::Covered, .pre = observed(1220, 20, 1'767'398'399'000), .post = shared});
            ratings.Insert(11, {.ratingKey = "2v2", .segment = "s", .ordinal = 2, .coverage = RatingCoverage::Open, .pre = shared, .post = {RatingSideState::Estimated, 1239}});
            ratings.Insert(12, {.ratingKey = "2v2", .segment = "s", .ordinal = 3, .coverage = RatingCoverage::Open});
        }

        DatabaseManager db;
    };

    class PauseReads {
      public:
        PauseReads(sqlite3* conn, std::string_view sql) : m_conn(conn), m_sql(sql) {
            sqlite3_trace_v2(conn, SQLITE_TRACE_STMT, [](unsigned, void* context, void* statement, void*) {
                auto& self = *static_cast<PauseReads*>(context);
                if (self.m_next == self.gates.size() ||
                    std::string_view(sqlite3_sql(static_cast<sqlite3_stmt*>(statement))).find(self.m_sql) == std::string_view::npos)
                    return 0;
                auto& gate = self.gates[self.m_next++];
                gate.entered.set_value();
                gate.release.Wait();
                return 0; }, this);
        }

        ~PauseReads() {
            sqlite3_trace_v2(m_conn, 0, nullptr, nullptr);
        }

        struct Gate {
            std::promise<void> entered;
            std::future<void> started = entered.get_future();
            TestReleaseGate release;
        };
        std::array<Gate, 2> gates;

      private:
        sqlite3* m_conn;
        std::string_view m_sql;
        size_t m_next = 0;
    };
}

TEST_F(HistoryReadModels, SupersededPageNeverPublishesWhileLatestQueryIsPaused) {
    auto& page = db.MatchPageModel();
    MatchPageKey key{{.account = "Steam|A", .arena = "DFH Stadium"}};
    PauseReads reads(db.GetRawDb(), "WITH AccountMatches");
    const auto first = page.Use(key);
    const bool began = reads.gates[0].started.wait_for(3s) == std::future_status::ready;
    key.query.arena = "Mannfield";
    const auto second = page.Use(key);
    EXPECT_TRUE(reads.gates[0].release.Release()) << "First page read gate timed out after 10 seconds";
    const bool restarted = reads.gates[1].started.wait_for(3s) == std::future_status::ready;
    const auto during = page.Read();
    EXPECT_TRUE(reads.gates[1].release.Release()) << "Second page read gate timed out after 10 seconds";
    ASSERT_TRUE(began && restarted);
    EXPECT_EQ(first.state, ReadState::Loading);
    EXPECT_EQ(second.state, ReadState::Loading);
    EXPECT_EQ(during.state, ReadState::Loading);
    EXPECT_FALSE(during.value);
    ASSERT_TRUE(WaitForTestCondition([&] { return page.Read().state == ReadState::Ready; }));
    const auto ready = page.Read().value;
    ASSERT_EQ(ready->rows.size(), 1u);
    EXPECT_EQ(ready->total, 1);
    EXPECT_EQ(ready->rows.front().matchGuid, "second");
}

TEST_F(HistoryReadModels, SupersededDetailDoesNotPublishForPriorMatchOrAccount) {
    auto& detail = db.MatchDetailModel();
    PauseReads reads(db.GetRawDb(), "COALESCE(result_pending, 0), rating_generation IS NOT NULL");
    detail.Use({1, "Steam|A"});
    const bool began = reads.gates[0].started.wait_for(3s) == std::future_status::ready;
    detail.Use({2, "Steam|A"});
    const auto selected = detail.Use({std::string("second"), "Steam|B"});
    EXPECT_TRUE(reads.gates[0].release.Release()) << "First detail read gate timed out after 10 seconds";
    const bool restarted = reads.gates[1].started.wait_for(3s) == std::future_status::ready;
    const auto during = detail.Read();
    EXPECT_TRUE(reads.gates[1].release.Release()) << "Second detail read gate timed out after 10 seconds";
    ASSERT_TRUE(began && restarted);
    EXPECT_EQ(selected.state, ReadState::Loading);
    EXPECT_EQ(during.state, ReadState::Loading);
    EXPECT_FALSE(during.value);
    ASSERT_TRUE(WaitForTestCondition([&] { return detail.Read().state == ReadState::Ready; }));
    const auto ready = detail.Read().value;
    EXPECT_TRUE(ready->found);
    EXPECT_EQ(ready->matchGuid, "second");
    EXPECT_EQ(ready->accountPrimaryId, "Steam|B");
    EXPECT_EQ(ready->mmrAfter, 1300);
    EXPECT_EQ(ready->mmrAfterStatus, HistoryRatingStatus::Legacy);
}

TEST_F(HistoryReadModels, SqlErrorsDoNotPublishEmptyPagesOrPartialDetailsAndRecoverOnSameKey) {
    auto& page = db.MatchPageModel();
    auto& detail = db.MatchDetailModel();
    const MatchPageKey pageKey{{.account = "Steam|A"}};
    const MatchDetailKey detailKey{2, "Steam|A"};
    ASSERT_EQ(sqlite3_set_authorizer(db.GetRawDb(), [](void*, int action, const char* table, const char* column, const char*, const char*) { return action == SQLITE_READ && std::string_view(table) == "MatchPlayers" && std::string_view(column) == "mmr"
                                                                                                                                                        ? SQLITE_DENY
                                                                                                                                                        : SQLITE_OK; }, nullptr), SQLITE_OK);
    page.Use(pageKey);
    detail.Use(detailKey);
    ASSERT_TRUE(WaitForTestCondition([&] {
        return page.Read().state == ReadState::Failed && detail.Read().state == ReadState::Failed;
    }));
    EXPECT_FALSE(page.Read().value);
    EXPECT_FALSE(detail.Read().value);
    ASSERT_EQ(sqlite3_set_authorizer(db.GetRawDb(), nullptr, nullptr), SQLITE_OK);
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto p = page.Use(pageKey);
        const auto d = detail.Use(detailKey);
        return p.state == ReadState::Ready && d.state == ReadState::Ready;
    }));
    EXPECT_EQ(page.Read().value->total, 2);
    EXPECT_EQ(detail.Read().value->mmrAfter, 1190);
    EXPECT_EQ(detail.Read().value->mmrAfterStatus, HistoryRatingStatus::Legacy);
}

TEST_F(HistoryReadModels, NoMatchesAndMissingGuidAreReady) {
    auto& page = db.MatchPageModel();
    auto& detail = db.MatchDetailModel();
    page.Use({MatchQuery{.account = "Steam|nobody"}});
    detail.Use({std::string("missing"), "Steam|A"});
    ASSERT_TRUE(WaitForTestCondition([&] { return page.Read().state == ReadState::Ready && detail.Read().state == ReadState::Ready; }));
    EXPECT_TRUE(page.Read().value->rows.empty());
    EXPECT_EQ(page.Read().value->total, 0);
    EXPECT_FALSE(detail.Read().value->found);
}

TEST_F(HistoryReadModels, MatchSaveReloadsTheSamePageAndPriorMmrWithoutEmptyingEitherSlot) {
    auto& page = db.MatchPageModel();
    auto& detail = db.MatchDetailModel();
    page.Use({MatchQuery{.account = "Steam|A"}});
    detail.Use({2, "Steam|A"});
    ASSERT_TRUE(WaitForTestCondition([&] { return page.Read().state == ReadState::Ready && detail.Read().state == ReadState::Ready; }));
    const auto oldPage = page.Read().value;
    const auto oldDetail = detail.Read().value;
    ASSERT_EQ(oldDetail->mmrBefore, 1200);

    MatchSaveSnapshot match;
    match.matchGuid = "inserted-between";
    match.arenaName = "DFH Stadium";
    match.playlistId = 11;
    match.myTeam = match.winnerTeam = 0;
    match.validResult = true;
    match.endedAtUnixMs = 1'767'268'800'000LL;
    match.ratingCapture = MatchRatingCapture{"native-insert", 1};
    match.myPrimaryId = "Steam|A";
    match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .team = 0, .mmr = 1225};

    PauseReads reads(db.GetRawDb(), "WITH AccountMatches");
    // In-memory reads hold the writer lock while paused, so a session backfill inside SaveMatch would deadlock.
    db.SaveMatch(match, std::nullopt);
    const bool reloading = reads.gates[0].started.wait_for(3s) == std::future_status::ready;
    const auto duringPage = page.Read();
    const auto duringDetail = detail.Read();
    EXPECT_TRUE(reads.gates[0].release.Release()) << "First page read gate timed out after 10 seconds";
    EXPECT_TRUE(reads.gates[1].release.Release()) << "Second page read gate timed out after 10 seconds";
    ASSERT_TRUE(reloading);
    EXPECT_EQ(duringPage.state, ReadState::Loading);
    EXPECT_EQ(duringPage.value, oldPage);
    EXPECT_EQ(duringDetail.state, ReadState::Loading);
    EXPECT_EQ(duringDetail.value, oldDetail);
    ASSERT_TRUE(WaitForTestCondition([&] { return page.Read().state == ReadState::Ready && detail.Read().state == ReadState::Ready; }));
    ASSERT_EQ(page.Read().value->rows.size(), 3u);
    EXPECT_EQ(page.Read().value->rows[1].matchGuid, "inserted-between");
    EXPECT_EQ(detail.Read().value->matchGuid, "second");
    EXPECT_EQ(detail.Read().value->mmrBefore, 1200);
}

TEST_F(HistoryReadModels, ReplayLinksReloadBothSlotsButUploadStatusDoesNot) {
    auto& page = db.MatchPageModel();
    auto& detail = db.MatchDetailModel();
    page.Use({MatchQuery{.account = "Steam|A"}});
    detail.Use({2, "Steam|A"});
    const auto ready = [&] { return page.Read().state == ReadState::Ready && detail.Read().state == ReadState::Ready; };
    ASSERT_TRUE(WaitForTestCondition(ready));

    const auto pageRevision = page.Read().revision;
    const auto detailRevision = detail.Read().revision;
    ASSERT_TRUE(db.RecordDiscoveredReplay("second.replay", "second.replay", "second", "pending", "", std::string(64, 'a'), "private"));
    const auto replay = db.GetReplayUploadByPath("second.replay");
    ASSERT_TRUE(replay);
    ASSERT_TRUE(db.UpdateReplayUploadState(replay->id, "pending", 1, 0, 0, "retry"));
    EXPECT_EQ(page.Read().revision, pageRevision);
    EXPECT_EQ(detail.Read().revision, detailRevision);

    constexpr auto url = "https://ballchasing.com/replay/example";
    ASSERT_TRUE(db.UpdateReplayUploadState(replay->id, "uploaded", 2, 0, 200, "", "example", url));
    ASSERT_TRUE(WaitForTestCondition(ready));
    EXPECT_EQ(page.Read().value->rows.front().ballchasingUrl, url);
    EXPECT_EQ(detail.Read().value->ballchasingUrl, url);
}

TEST_F(HistoryReadModels, PendingMatchStaysOutOfTheMainListUntilConfirmation) {
    auto& page = db.MatchPageModel();
    auto& detail = db.MatchDetailModel();
    const MatchDetailKey detailKey{std::string("pending"), "Steam|A"};
    page.Use({MatchQuery{.account = "Steam|A"}});
    detail.Use(detailKey);
    const auto ready = [&] { return page.Read().state == ReadState::Ready && detail.Read().state == ReadState::Ready; };
    ASSERT_TRUE(WaitForTestCondition(ready));

    MatchSaveSnapshot match;
    match.matchGuid = "pending";
    match.arenaName = "DFH Stadium";
    match.playlistId = 11;
    match.myTeam = match.winnerTeam = 0;
    match.validResult = match.resultPending = true;
    match.endedAtUnixMs = 1'767'268'800'000LL;
    match.myPrimaryId = "Steam|A";
    match.ratingCapture = MatchRatingCapture{"pending-rating", 1};
    match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .team = 0, .mmr = 1225};
    db.SaveMatch(match);
    ASSERT_TRUE(WaitForTestCondition(ready));
    EXPECT_EQ(page.Read().value->rows.size(), 2u);
    EXPECT_TRUE(detail.Read().value->pending);

    match.resultPending = match.validResult = false;
    db.SaveMatch(match);
    ASSERT_TRUE(WaitForTestCondition(ready));
    EXPECT_EQ(page.Read().value->rows.size(), 2u);
    EXPECT_FALSE(detail.Read().value->found);

    match.resultPending = match.validResult = true;
    db.SaveMatch(match);
    ASSERT_TRUE(WaitForTestCondition(ready));
    match.resultPending = false;
    db.SaveMatch(match);
    ASSERT_TRUE(WaitForTestCondition(ready));
    EXPECT_TRUE(detail.Read().value->found);
    ASSERT_EQ(page.Read().value->rows.size(), 3u);
    EXPECT_EQ(page.Read().value->rows[1].matchGuid, "pending");
}

TEST_F(HistoryReadModels, ReplayOnlyMergeReloadsHistoryEvenWithoutNewMatches) {
    auto& page = db.MatchPageModel();
    auto& detail = db.MatchDetailModel();
    page.Use({MatchQuery{.account = "Steam|A"}});
    detail.Use({2, "Steam|A"});
    const auto ready = [&] { return page.Read().state == ReadState::Ready && detail.Read().state == ReadState::Ready; };
    ASSERT_TRUE(WaitForTestCondition(ready));
    ASSERT_TRUE(page.Read().value->rows.front().ballchasingUrl.empty());
    ASSERT_TRUE(detail.Read().value->ballchasingUrl.empty());

    TempDirectory temp;
    const auto path = (temp.path / "history.db").string();
    constexpr auto url = "https://ballchasing.com/replay/import";
    {
        DatabaseManager source;
        ASSERT_TRUE(source.Initialize(path));
        ASSERT_TRUE(source.RecordDiscoveredReplay("import.replay", "import.replay", "second", "pending", "", std::string(64, 'a'), "private"));
        const auto replay = source.GetReplayUploadByPath("import.replay");
        ASSERT_TRUE(replay);
        ASSERT_TRUE(source.UpdateReplayUploadState(replay->id, "uploaded", 1, 0, 200, "", "import", url));
    }
    const auto merge = db.MergeDatabase(path);
    ASSERT_TRUE(merge.success) << merge.error;
    EXPECT_EQ(merge.matchesImported, 0);
    ASSERT_TRUE(WaitForTestCondition(ready));
    EXPECT_EQ(page.Read().value->rows.front().ballchasingUrl, url);
    EXPECT_EQ(detail.Read().value->ballchasingUrl, url);
}

TEST_F(HistoryReadModels, NativeSidesOwnTheDeltaAndRosterUsesPre) {
    using namespace database::repository;
    ASSERT_EQ(sqlite3_exec(db.GetRawDb(), R"(
        INSERT INTO Matches(id, timestamp, rating_generation, rating_owner, rating_order, playlist_id, gamemode, win)
        VALUES (3, '2026-01-03 00:00:00', 'generation', 'Steam|A', 1, 11, '2v2', 1),
               (4, '2026-01-04 00:00:00', 'generation', 'Steam|A', 2, 11, '2v2', 1),
               (5, '2026-01-05 00:00:00', 'generation', 'Steam|A', 3, 11, '2v2', 1),
               (6, '2026-01-06 00:00:00', 'generation', 'Steam|A', 4, 11, '2v2', 1);
        INSERT INTO MatchPlayers(id, match_id, primary_id, name, team, mmr)
        VALUES (10, 3, 'Steam|A', 'A', 0, 800),
               (11, 4, 'Steam|A', 'A', 0, 800),
               (12, 5, 'Steam|A', 'A', 0, 800),
               (13, 6, 'Steam|A', 'A', 0, 800);
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    const auto observed = [](int mmr, int count, int64_t time) {
        return RatingSide{RatingSideState::Observed, mmr,
                          RatingEvidence{"Tracker", time, count, "2v2", time, time}};
    };
    const auto pre = observed(1400, 12, 1'767'441'599'000);
    const auto post = observed(1400, 13, 1'767'441'600'000);
    database::sqlite::Connection conn(db.GetRawDb(), false);
    MatchRatingAttributions ratings(conn);
    ratings.Insert(10, {.ratingKey = "2v2", .segment = "one", .ordinal = 1, .coverage = RatingCoverage::Covered, .pre = pre, .post = post});
    ratings.Insert(11, {.ratingKey = "2v2", .segment = "one", .ordinal = 2, .coverage = RatingCoverage::Open, .pre = post, .post = {RatingSideState::Estimated, 1409}});
    ratings.Insert(12, {.ratingKey = "2v2", .segment = "break", .ordinal = 1, .coverage = RatingCoverage::ClosedGap, .pre = post, .post = {RatingSideState::Estimated, 1450}});
    ratings.Insert(13, {.ratingKey = "2v2", .segment = "open", .ordinal = 1, .coverage = RatingCoverage::Open, .pre = post});

    for (auto [id, preMmr, postMmr, delta, quality] :
         {std::tuple<int, std::optional<int>, std::optional<int>, std::optional<int>, HistoryRatingStatus>{
              3, 1400, 1400, 0, HistoryRatingStatus::Observed},
          {4, 1400, 1409, 9, HistoryRatingStatus::Estimated},
          {5, 1400, 1450, {}, HistoryRatingStatus::Unknown},
          {6, 1400, {}, {}, HistoryRatingStatus::Unknown}}) {
        SCOPED_TRACE(id);
        MatchDetail detail;
        ASSERT_TRUE(db.GetMatchDetail(id, detail, "Steam|A"));
        EXPECT_EQ(detail.mmrBefore, preMmr);
        EXPECT_EQ(detail.mmrAfter, postMmr);
        EXPECT_EQ(detail.mmrDelta, delta);
        EXPECT_EQ(detail.mmrDeltaStatus, quality);
        ASSERT_EQ(detail.ourTeam.size(), 1u);
        EXPECT_EQ(detail.ourTeam[0].mmr, preMmr.value_or(0));
        EXPECT_EQ(detail.ourTeam[0].mmrStatus, HistoryRatingStatus::Observed);
    }

    std::vector<MatchRow> rows;
    int total = 0;
    db.QueryMatches({.account = "Steam|A"}, rows, total);
    ASSERT_EQ(rows.size(), 6u);
    EXPECT_EQ(rows[2].mmrDelta, 9);
    EXPECT_EQ(rows[2].mmrDeltaStatus, HistoryRatingStatus::Estimated);
    EXPECT_EQ(rows[3].mmrDelta, 0);
    EXPECT_EQ(rows[3].mmrDeltaStatus, HistoryRatingStatus::Observed);
    EXPECT_EQ(rows[4].mmrDelta, -10);
    EXPECT_EQ(rows[4].mmrDeltaStatus, HistoryRatingStatus::Legacy);
}

TEST_F(HistoryReadModels, RecapArchiveRequiresExactSessionAndLocalAccount) {
    ASSERT_EQ(sqlite3_exec(db.GetRawDb(), R"(
        INSERT INTO Sessions(id, account) VALUES (10, 'Steam|A'), (11, 'Steam|A'), (12, 'Steam|B');
        UPDATE Matches SET session_id = 11 WHERE id = 1;
        UPDATE Matches SET session_id = 10, our_score = 0, their_score = 2 WHERE id = 2;
        INSERT INTO Matches(id, timestamp, session_id, match_guid, gamemode, win, our_score, their_score, result_pending)
        VALUES (3, '2026-01-02 00:00:00', 10, NULL, '2v2', 1, 2, NULL, 0),
               (4, '2026-01-02 00:00:00', 12, 'other-session', '2v2', 1, 3, 1, 0),
               (5, '2026-01-02 00:00:00', 10, 'pending', '2v2', 1, 1, 0, 1),
               (6, '2026-01-02 00:00:00', 10, 'no-result', '2v2', NULL, NULL, NULL, 0);
        INSERT INTO MatchPlayers(match_id, primary_id, name, team, is_opponent)
        VALUES (2, 'Steam|C', 'Third', 0, 0), (2, 'Steam|D', 'Opponent', 1, 1),
               (3, 'Steam|A', 'Renamed', 1, 0), (4, 'Steam|B', 'B', 0, 0),
               (4, 'Steam|A', 'A', 0, 0), (5, 'Steam|A', 'A', 0, 0), (6, 'Steam|A', 'A', 0, 0);
        INSERT INTO MatchPlayerStats(match_id, primary_id, score, goals, assists, saves, shots)
        VALUES (2, 'Steam|A', 223, 0, NULL, 3, 2), (2, 'Steam|B', 140, 0, 0, 1, 1);
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    auto& model = db.RecapMatchesModel();
    const auto ready = [&] { return model.Read().state == ReadState::Ready; };
    model.Use({"Steam|A", 10, {"first", "other-session"}});
    ASSERT_TRUE(WaitForTestCondition(ready));
    const auto rows = model.Read().value;
    ASSERT_EQ(rows->size(), 2u);
    const auto& loss = rows->front();
    EXPECT_EQ(loss.matchId, 2);
    EXPECT_EQ(loss.localPlayerName, "A");
    EXPECT_EQ(loss.arena, "Mannfield");
    EXPECT_FALSE(loss.win);
    EXPECT_TRUE(loss.hasScore);
    EXPECT_EQ(loss.ourScore, 0);
    EXPECT_EQ(loss.theirScore, 2);
    EXPECT_EQ(loss.teammates, (std::vector<std::string>{"B", "Third"}));
    EXPECT_EQ(loss.myScore, 223);
    EXPECT_EQ(loss.myGoals, 0);
    EXPECT_FALSE(loss.myAssists);
    EXPECT_EQ(loss.mySaves, 3);
    EXPECT_EQ(loss.myShots, 2);
    EXPECT_EQ(loss.mmrBefore, 1200);
    EXPECT_EQ(loss.mmrDelta, -10);
    EXPECT_EQ(loss.mmrDeltaStatus, HistoryRatingStatus::Legacy);
    const auto& incomplete = rows->back();
    EXPECT_EQ(incomplete.matchId, 3);
    EXPECT_TRUE(incomplete.matchGuid.empty());
    EXPECT_EQ(incomplete.localPlayerName, "Renamed");
    EXPECT_FALSE(incomplete.hasScore);
    EXPECT_FALSE(incomplete.myGoals);
    EXPECT_FALSE(incomplete.mmrAfter);
    EXPECT_FALSE(incomplete.mmrDelta);

    for (const auto& key : {RecapMatchesKey{"Steam|B", 10}, RecapMatchesKey{"Steam|A", 12},
                            RecapMatchesKey{"Steam|A", 99, {"second"}}, RecapMatchesKey{"Steam|A", 0, {"other-session"}},
                            RecapMatchesKey{"", 10}, RecapMatchesKey{"Steam|A"}}) {
        EXPECT_FALSE(model.Use(key).value);
        ASSERT_TRUE(WaitForTestCondition(ready));
        EXPECT_TRUE(model.Read().value->empty());
    }
}

TEST_F(HistoryReadModels, RecapLiveUsesOnlyRequestedGuidsAndNativeRatingSides) {
    ASSERT_NO_FATAL_FAILURE(SeedNativePostRatings());
    ASSERT_EQ(sqlite3_exec(db.GetRawDb(), R"(
        INSERT INTO Matches(id, timestamp, match_guid, gamemode, playlist_id, win, rating_owner)
        VALUES (6, '2026-01-04 12:00:00', 'casual', '2v2', 2, 0, NULL),
               (7, '2026-01-04 13:00:00', 'foreign', '2v2', 11, 1, 'Steam|B'),
               (8, '2026-01-04 14:00:00', '', '2v2', 11, 1, NULL);
        INSERT INTO MatchPlayers(match_id, primary_id, name, team, mmr)
        VALUES (6, 'Steam|A', 'A', 0, 800), (7, 'Steam|A', 'A', 0, 1111), (8, 'Steam|A', 'A', 0, 1222);
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    auto& model = db.RecapMatchesModel();
    model.Use({"Steam|A", 0, {"unknown", "estimated", "", "missing", "observed", "casual", "estimated", "foreign"}});
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Read().state == ReadState::Ready; }));
    const auto rows = model.Read().value;
    ASSERT_EQ(rows->size(), 4u);
    const auto& observed = (*rows)[0];
    EXPECT_EQ(observed.matchGuid, "observed");
    EXPECT_EQ(observed.playlist, "Doubles");
    EXPECT_TRUE(observed.ranked);
    EXPECT_EQ(observed.mmrBefore, 1220);
    EXPECT_EQ(observed.mmrAfter, 1230);
    EXPECT_EQ(observed.mmrDelta, 10);
    EXPECT_EQ(observed.mmrDeltaStatus, HistoryRatingStatus::Observed);
    const auto& estimated = (*rows)[1];
    EXPECT_EQ(estimated.matchGuid, "estimated");
    EXPECT_EQ(estimated.mmrBeforeStatus, HistoryRatingStatus::Observed);
    EXPECT_EQ(estimated.mmrAfter, 1239);
    EXPECT_EQ(estimated.mmrAfterStatus, HistoryRatingStatus::Estimated);
    EXPECT_EQ(estimated.mmrDelta, 9);
    EXPECT_EQ(estimated.mmrDeltaStatus, HistoryRatingStatus::Estimated);
    const auto& casual = (*rows)[2];
    EXPECT_EQ(casual.playlistId, 2);
    EXPECT_EQ(casual.gamemode, "casual");
    EXPECT_EQ(casual.playlist, "Casual");
    EXPECT_FALSE(casual.ranked);
    EXPECT_FALSE(casual.mmrBefore);
    EXPECT_EQ(casual.mmrAfter, 800);
    EXPECT_FALSE(casual.mmrDelta);
    const auto& unknown = (*rows)[3];
    EXPECT_EQ(unknown.matchGuid, "unknown");
    EXPECT_FALSE(unknown.mmrBefore);
    EXPECT_FALSE(unknown.mmrAfter);
    EXPECT_FALSE(unknown.mmrDelta);
    EXPECT_EQ(unknown.mmrAfterStatus, HistoryRatingStatus::Unknown);
}

TEST_F(HistoryReadModels, RecapLegacyEstimatesStayWithinTheirRatingBucket) {
    ASSERT_EQ(sqlite3_exec(db.GetRawDb(), R"(
        UPDATE Matches SET gamemode = '', playlist_id = CASE id WHEN 1 THEN 11 ELSE 10 END;
        INSERT INTO Matches(id, timestamp, match_guid, gamemode, playlist_id, win, result_pending)
        VALUES (3, '2026-01-03 00:00:00', 'stuck', '', 11, 0, 1),
               (4, '2026-01-04 00:00:00', 'closing', '', 11, 0, 0),
               (5, '2026-01-05 00:00:00', 'duel', '', 10, 1, 0);
        INSERT INTO MatchPlayers(match_id, primary_id, mmr, mmr_estimated)
        VALUES (3, 'Steam|A', 1200, 1), (4, 'Steam|A', 1180, 0), (5, 'Steam|A', 1204, 1);
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    auto& model = db.RecapMatchesModel();
    model.Use({"Steam|A", 0, {"duel", "closing", "stuck"}});
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Read().state == ReadState::Ready; }));
    const auto rows = model.Read().value;
    ASSERT_EQ(rows->size(), 2u);
    EXPECT_EQ(rows->front().gamemode, "2v2");
    EXPECT_EQ(rows->front().mmrBefore, 1190);
    EXPECT_EQ(rows->front().mmrBeforeStatus, HistoryRatingStatus::Estimated);
    EXPECT_EQ(rows->front().mmrAfter, 1180);
    EXPECT_EQ(rows->front().mmrDelta, -10);
    EXPECT_EQ(rows->front().mmrDeltaStatus, HistoryRatingStatus::Estimated);
    EXPECT_EQ(rows->back().gamemode, "1v1");
    EXPECT_EQ(rows->back().mmrBefore, 1190);
    EXPECT_EQ(rows->back().mmrBeforeStatus, HistoryRatingStatus::Legacy);
    EXPECT_EQ(rows->back().mmrAfterStatus, HistoryRatingStatus::Estimated);
    EXPECT_EQ(rows->back().mmrDelta, 14);
    EXPECT_EQ(rows->back().mmrDeltaStatus, HistoryRatingStatus::Estimated);
}

TEST_F(HistoryReadModels, RecapReloadsWhenSessionMembershipIsLinked) {
    SessionRecap session;
    session.account = "Steam|A";
    session.valid = true;
    session.ratingGeneration = "g";
    session.endedAtUnix = 1'767'600'000;
    session.id = db.SaveSession(session);
    ASSERT_GT(session.id, 0);
    ASSERT_NO_FATAL_FAILURE(SeedNativePostRatings());

    auto& model = db.RecapMatchesModel();
    model.Use({session.account, session.id});
    const auto ready = [&] { return model.Read().state == ReadState::Ready; };
    ASSERT_TRUE(WaitForTestCondition(ready));
    EXPECT_TRUE(model.Read().value->empty());
    ASSERT_TRUE(db.UpdateSession(session));
    ASSERT_TRUE(WaitForTestCondition(ready));
    const auto rows = model.Read().value;
    ASSERT_EQ(rows->size(), 3u);
    EXPECT_EQ(rows->front().matchGuid, "observed");
    EXPECT_EQ(rows->back().matchGuid, "unknown");
}

TEST_F(HistoryReadModels, RecapRefreshesOnSaveRatingCorrectionAndDeletion) {
    using namespace database::repository;
    auto& model = db.RecapMatchesModel();
    model.Use({"Steam|A", 0, {"saved"}});
    const auto ready = [&] { return model.Read().state == ReadState::Ready; };
    ASSERT_TRUE(WaitForTestCondition(ready));
    ASSERT_TRUE(model.Read().value->empty());

    MatchSaveSnapshot match;
    match.matchGuid = "saved";
    match.arenaName = "DFH Stadium";
    match.playlistId = 11;
    match.myTeam = match.winnerTeam = 0;
    match.validResult = true;
    match.endedAtUnixMs = 1'767'398'400'000;
    match.myPrimaryId = "Steam|A";
    match.ratingCapture = MatchRatingCapture{"recap", 1};
    match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .name = "Local", .team = 0};
    match.localRating = MatchRatingAttribution{.ratingKey = "2v2", .segment = "recap", .ordinal = 1, .coverage = RatingCoverage::Open, .pre = {RatingSideState::Estimated, 1190}};
    db.SaveMatch(match, std::nullopt);
    ASSERT_TRUE(WaitForTestCondition(ready));
    ASSERT_EQ(model.Read().value->size(), 1u);
    EXPECT_EQ(model.Read().value->front().localPlayerName, "Local");
    EXPECT_FALSE(model.Read().value->front().mmrAfter);

    MatchRatingWrite correction{*match.ratingCapture, match.matchGuid, match.myPrimaryId, *match.localRating};
    correction.attribution.post = {RatingSideState::Estimated, 1198};
    ASSERT_TRUE(db.ApplyRatingSpan({&correction, 1}));
    ASSERT_TRUE(WaitForTestCondition(ready));
    ASSERT_EQ(model.Read().value->size(), 1u);
    EXPECT_EQ(model.Read().value->front().mmrDelta, 8);
    std::string error;
    ASSERT_TRUE(db.DeleteLocalMatchHistory(error)) << error;
    ASSERT_TRUE(WaitForTestCondition(ready));
    EXPECT_TRUE(model.Read().value->empty());
}

TEST_F(HistoryReadModels, RecentUsesPostSidesInsteadOfTheSavedRosterRating) {
    ASSERT_NO_FATAL_FAILURE(SeedNativePostRatings());
    auto& model = db.RecentMatchesModel();
    model.Use(RecentMatchesKey::View{"Steam|A", 10});
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Read().state == ReadState::Ready; }));
    const auto recent = model.Read().value;
    ASSERT_EQ(recent->size(), 5u);
    EXPECT_EQ((*recent)[0].matchGuid, "unknown");
    EXPECT_EQ((*recent)[0].mmr, 0);
    EXPECT_FALSE((*recent)[0].mmrEstimated);
    EXPECT_EQ((*recent)[1].matchGuid, "estimated");
    EXPECT_EQ((*recent)[1].mmr, 1239);
    EXPECT_TRUE((*recent)[1].mmrEstimated);
    EXPECT_EQ((*recent)[2].matchGuid, "observed");
    EXPECT_EQ((*recent)[2].mmr, 1230);
    EXPECT_FALSE((*recent)[2].mmrEstimated);
    EXPECT_EQ((*recent)[3].mmr, 1190);
    EXPECT_EQ((*recent)[4].mmr, 1200);
    EXPECT_FALSE((*recent)[0].mmrDelta);
    EXPECT_EQ((*recent)[0].mmrDeltaStatus, HistoryRatingStatus::Unknown);
    EXPECT_EQ((*recent)[1].mmrDelta, 9);
    EXPECT_EQ((*recent)[1].mmrDeltaStatus, HistoryRatingStatus::Estimated);
    EXPECT_EQ((*recent)[2].mmrDelta, 10);
    EXPECT_EQ((*recent)[2].mmrDeltaStatus, HistoryRatingStatus::Observed);
    EXPECT_EQ((*recent)[3].mmrDelta, -10);
    EXPECT_EQ((*recent)[3].mmrDeltaStatus, HistoryRatingStatus::Legacy);
    EXPECT_FALSE((*recent)[4].mmrDelta);
    EXPECT_EQ((*recent)[4].mmrStatus, HistoryRatingStatus::Legacy);
}

TEST(HistoryReadModelsRestart, PendingRecentSurvivesRestartAndPromotesSameGuid) {
    using namespace database::repository;
    TempDirectory temp;
    const auto path = (temp.path / "pending.db").string();
    MatchSaveSnapshot match;
    match.arenaName = "DFH Stadium";
    match.playlistId = 10;
    match.matchGuid = "fixture-15-tie";
    match.myPrimaryId = "Steam|A";
    match.myTeam = 0;
    match.winnerTeam = 1;
    match.validResult = true;
    match.resultPending = true;
    match.score[0] = match.score[1] = 1;
    match.endedAtUnixMs = 1300;
    match.ratingCapture = MatchRatingCapture{"pending-generation", 1};
    const auto side = [](int mmr, int count, int64_t at) {
        return RatingSide{RatingSideState::Observed, mmr, RatingEvidence{"Tracker", at, count, "10", at, at}};
    };
    match.localRating = MatchRatingAttribution{.ratingKey = "1v1", .segment = "pending-generation:1", .ordinal = 1, .coverage = RatingCoverage::Open, .pendingOutcomeJson = R"({"v":1,"disappeared":false})", .pre = side(1200, 20, 1200)};
    match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .name = "A", .team = 0, .mmr = 1200};
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        db.SaveMatch(match);
    }
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(path));
    const auto key = RecentMatchesKey::View{match.myPrimaryId, 10};
    db.RecentHistory(key);
    ASSERT_TRUE(WaitForTestCondition([&] { return db.RecentMatchesModel().Read().state == ReadState::Ready; }));
    const auto before = db.RecentHistory(key);
    ASSERT_TRUE(before.value);
    ASSERT_EQ(before.value->size(), 1u);
    const auto id = before.value->front().matchId;
    EXPECT_EQ(before.value->front().matchGuid, match.matchGuid);
    EXPECT_TRUE(before.value->front().pendingTrackerConfirmation);
    EXPECT_EQ(before.value->front().mmr, 0);
    EXPECT_FALSE(before.value->front().mmrDelta);
    const auto restored = db.LoadOpenRatingWork();
    ASSERT_EQ(restored.size(), 1u);
    EXPECT_EQ(restored.front().match.matchGuid, match.matchGuid);
    EXPECT_FALSE(restored.front().win);
    auto observed = restored.front().match.attribution;
    observed.coverage = RatingCoverage::Covered;
    observed.post = side(1209, 21, 1400);
    SideEffects confirm;
    confirm.ratingSpans.push_back({MatchRatingWrite{*match.ratingCapture, match.matchGuid, match.myPrimaryId, observed, true, true}});
    db.AcceptHistoryEffects(HistoryOverlayInputFromEffects(confirm));
    const auto unsaved = db.RecentHistory(key);
    ASSERT_EQ(unsaved.value->size(), 1u);
    EXPECT_EQ(unsaved.value->front().matchId, id);
    EXPECT_EQ(unsaved.value->front().mmr, 1209);
    EXPECT_TRUE(unsaved.value->front().win);
    EXPECT_FALSE(unsaved.value->front().pendingTrackerConfirmation);
    ASSERT_TRUE(db.ApplyRatingSpan(confirm.ratingSpans.front()));
    ASSERT_TRUE(WaitForTestCondition([&] { return db.RecentMatchesModel().Read().state == ReadState::Ready; }));
    const auto after = db.RecentHistory(key);
    ASSERT_EQ(after.value->size(), 1u);
    EXPECT_EQ(after.value->front().matchId, id);
    EXPECT_EQ(after.value->front().mmr, 1209);
    EXPECT_EQ(after.value->front().mmrDelta, 9);
}

TEST(HistoryReadModelsRestart, RecentRetainsFailedCaptureUntilAccountChangesOrDelete) {
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    const auto key = RecentMatchesKey::View{"Steam|A", 10};
    db.RecentHistory(key);
    ASSERT_TRUE(WaitForTestCondition([&] { return db.RecentMatchesModel().Read().state == ReadState::Ready; }));
    MatchSaveSnapshot match;
    match.arenaName = "DFH Stadium";
    match.playlistId = 10;
    match.matchGuid = "failed";
    match.myPrimaryId = "Steam|A";
    match.myTeam = match.winnerTeam = 0;
    match.validResult = true;
    match.resultPending = true;
    match.endedAtUnixMs = 2000;
    match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .name = "A", .team = 0};
    SideEffects pending;
    pending.provisionalSaveSnapshot = match;
    db.AcceptHistoryEffects(HistoryOverlayInputFromEffects(pending));
    ASSERT_EQ(db.RecentHistory(key).value->size(), 1u);
    ASSERT_EQ(sqlite3_exec(db.GetRawDb(), "CREATE TRIGGER reject_match BEFORE INSERT ON Matches BEGIN SELECT RAISE(ABORT, 'test'); END;", nullptr, nullptr, nullptr), SQLITE_OK);
    db.SaveMatch(match);
    db.RecentMatchesModel().InvalidateAll();
    ASSERT_TRUE(WaitForTestCondition([&] { return db.RecentMatchesModel().Read().state == ReadState::Ready; }));
    ASSERT_EQ(db.RecentHistory(key).value->size(), 1u);
    EXPECT_TRUE(db.RecentHistory(key).value->front().pendingTrackerConfirmation);
    db.RecentHistory({"Steam|B", 10});
    db.RecentHistory(key);
    ASSERT_TRUE(WaitForTestCondition([&] { return db.RecentMatchesModel().Read().state == ReadState::Ready; }));
    EXPECT_TRUE(db.RecentHistory(key).value->empty());
    db.AcceptHistoryEffects(HistoryOverlayInputFromEffects(pending));
    ASSERT_EQ(db.RecentHistory(key).value->size(), 1u);
    std::string error;
    ASSERT_TRUE(db.DeleteLocalMatchHistory(error)) << error;
    ASSERT_TRUE(WaitForTestCondition([&] { return db.RecentMatchesModel().Read().state == ReadState::Ready; }));
    EXPECT_TRUE(db.RecentHistory(key).value->empty());
}

TEST_F(HistoryReadModels, LifetimeUsesPostSidesAndMatchOwnedDeltas) {
    ASSERT_NO_FATAL_FAILURE(SeedNativePostRatings());
    using namespace database::repository;
    ASSERT_EQ(sqlite3_exec(db.GetRawDb(), R"(
        INSERT INTO Matches(id, timestamp, match_guid, rating_generation, rating_owner, rating_order, playlist_id, gamemode, win, result_pending)
        VALUES (6, '2026-01-06 00:00:00', 'provisional', 'g', 'Steam|A', 4, 11, '2v2', NULL, 1),
               (7, '2026-01-07 00:00:00', 'after-gap', 'g', 'Steam|A', 5, 11, '2v2', 1, 0);
        INSERT INTO MatchPlayers(id, match_id, primary_id, name, team, mmr)
        VALUES (13, 6, 'Steam|A', 'A', 0, 9999), (14, 7, 'Steam|A', 'A', 0, 0);
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    database::sqlite::Connection conn(db.GetRawDb(), false);
    MatchRatingAttributions ratings(conn);
    ratings.Insert(13, {.ratingKey = "2v2", .segment = "s", .ordinal = 4, .coverage = RatingCoverage::Open, .post = {RatingSideState::Estimated, 1250}});
    constexpr int64_t at = 1'767'744'000'000;
    ratings.Insert(14, {.ratingKey = "2v2", .segment = "new", .ordinal = 1, .coverage = RatingCoverage::Covered, .post = {RatingSideState::Observed, 1300, RatingEvidence{"Tracker", at, 28, "2v2", at, at}}});
    auto& model = db.LifetimeMmrModel();
    model.Use(LifetimeMmrKey::View{"Steam|A", "2v2"});
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Read().state == ReadState::Ready; }));
    const auto series = model.Read().value;
    EXPECT_EQ(series->ratings, (std::vector<float>{1200, 1190, 1230, 1239, 1300}));
    EXPECT_EQ(series->estimated, (std::vector<bool>{false, false, false, true, false}));
    ASSERT_EQ(series->deltas.size(), 5u);
    EXPECT_EQ(series->deltas[0].status, HistoryRatingStatus::Legacy);
    EXPECT_EQ(series->deltas[1].status, HistoryRatingStatus::Legacy);
    EXPECT_EQ(series->deltas[2].value, 10);
    EXPECT_EQ(series->deltas[2].status, HistoryRatingStatus::Observed);
    EXPECT_EQ(series->deltas[3].value, 9);
    EXPECT_EQ(series->deltas[3].status, HistoryRatingStatus::Estimated);
    EXPECT_FALSE(series->deltas[4].value);
    EXPECT_EQ(series->deltas[4].status, HistoryRatingStatus::Unknown);
}

TEST(HistoryReadModelsLifetime, AcceptedTailWinsUntilSavedPublicationCatchesUp) {
    using namespace database::repository;
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    const auto key = LifetimeMmrKey::View{"Steam|A", "2v2"};
    db.LifetimeHistory(key);
    ASSERT_TRUE(WaitForTestCondition([&] { return db.LifetimeMmrModel().Read().state == ReadState::Ready; }));
    EXPECT_TRUE(db.LifetimeHistory(key).value->ratings.empty());

    MatchSaveSnapshot match;
    match.arenaName = "DFH Stadium";
    match.matchGuid = "tail";
    match.playlistId = 11;
    match.myTeam = match.winnerTeam = 0;
    match.validResult = true;
    match.myPrimaryId = "Steam|A";
    match.endedAtUnixMs = 2000;
    match.ratingCapture = MatchRatingCapture{"tail-generation", 1};
    match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .name = "A", .team = 0, .mmr = 1200};
    const auto side = [](int mmr, int count, int64_t at) {
        return RatingSide{RatingSideState::Observed, mmr, RatingEvidence{"Tracker", at, count, "11", at, at}};
    };
    match.localRating = MatchRatingAttribution{.ratingKey = "2v2", .segment = "tail-generation:1", .ordinal = 1, .coverage = RatingCoverage::Open, .pre = side(1200, 20, 1000), .post = {RatingSideState::Estimated, 1209}};
    SideEffects insert;
    insert.saveMatch = true;
    insert.saveSnapshot = match;
    db.AcceptHistoryEffects(HistoryOverlayInputFromEffects(insert));
    auto view = db.LifetimeHistory(key);
    ASSERT_TRUE(view.value);
    EXPECT_EQ(view.value->ratings, std::vector<float>{1209});
    EXPECT_EQ(view.value->estimated, std::vector<bool>{true});
    EXPECT_EQ(view.value->deltas.front().value, 9);
    EXPECT_TRUE(db.LifetimeMmrModel().Read().value->ratings.empty());

    db.SaveMatch(match);
    EXPECT_EQ(db.LifetimeHistory(key).value->ratings, std::vector<float>{1209});
    ASSERT_TRUE(WaitForTestCondition([&] { return db.LifetimeMmrModel().Read().state == ReadState::Ready; }));
    view = db.LifetimeHistory(key);
    EXPECT_EQ(view.value->ratings, std::vector<float>{1209});
    EXPECT_EQ(view.value, db.LifetimeMmrModel().Read().value);

    auto observed = *match.localRating;
    observed.coverage = RatingCoverage::Covered;
    observed.post = side(1211, 21, 2000);
    SideEffects correction;
    correction.ratingSpans.push_back({MatchRatingWrite{*match.ratingCapture, match.matchGuid, match.myPrimaryId, observed, {}, false, 2000, true}});
    db.AcceptHistoryEffects(HistoryOverlayInputFromEffects(correction));
    EXPECT_EQ(db.LifetimeHistory(key).value->ratings, std::vector<float>{1211});
    EXPECT_EQ(db.LifetimeHistory(key).value->estimated, std::vector<bool>{false});
    EXPECT_EQ(db.LifetimeMmrModel().Read().value->ratings, std::vector<float>{1209});
    ASSERT_TRUE(db.ApplyRatingSpan(correction.ratingSpans.front()));
    EXPECT_EQ(db.LifetimeHistory(key).value->ratings, std::vector<float>{1211});
    ASSERT_TRUE(WaitForTestCondition([&] { return db.LifetimeMmrModel().Read().state == ReadState::Ready; }));
    EXPECT_EQ(db.LifetimeHistory(key).value, db.LifetimeMmrModel().Read().value);

    // A void accepted while the reader still publishes the old point must mask that point.
    SideEffects removal;
    removal.resolvedDestroyedMatch = ResolvedDestroyedMatch{.matchGuid = match.matchGuid, .account = match.myPrimaryId, .endedAtUnixMs = 2000};
    db.AcceptHistoryEffects(HistoryOverlayInputFromEffects(removal));
    EXPECT_TRUE(db.LifetimeHistory(key).value->ratings.empty());
    EXPECT_EQ(db.LifetimeMmrModel().Read().value->ratings, std::vector<float>{1211});
    db.LifetimeMmrModel().InvalidateAll();
    ASSERT_TRUE(WaitForTestCondition([&] { return db.LifetimeMmrModel().Read().state == ReadState::Ready; }));
    EXPECT_TRUE(db.LifetimeHistory(key).value->ratings.empty());
}

TEST(HistoryReadModelsLifetime, LinesJoinPointsOfOnePlaylistAndBestDoesNotStitchBuckets) {
    using namespace database::repository;
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    ASSERT_EQ(sqlite3_exec(db.GetRawDb(), R"(
        INSERT INTO Matches(id, timestamp, gamemode, win, match_guid, result_pending, rating_generation, rating_owner, rating_order)
        VALUES (1, '2026-01-01 00:00:00', '2v2', 1, NULL, 0, NULL, NULL, NULL),
               (2, '2026-01-01 00:00:00', '2v2', 1, NULL, 0, NULL, NULL, NULL),
               (3, '2026-01-02 00:00:00', '1v1', 1, 'different', 0, NULL, NULL, NULL),
               (4, '2026-01-03 00:00:00', '2v2', 1, 'native-a', 0, 'g', 'Steam|A', 1),
               (5, '2026-01-04 00:00:00', '2v2', NULL, 'pending', 1, 'g', 'Steam|A', 2),
               (6, '2026-01-05 00:00:00', '2v2', 1, 'native-b', 0, 'g', 'Steam|A', 3);
        INSERT INTO MatchPlayers(id, match_id, primary_id, name, team, mmr)
        VALUES (1, 1, 'Steam|A', 'A', 0, 1200), (2, 2, 'Steam|A', 'A', 0, 1200),
               (3, 3, 'Steam|A', 'A', 0, 1200), (4, 4, 'Steam|A', 'A', 0, 9999),
               (5, 5, 'Steam|A', 'A', 0, 9999), (6, 6, 'Steam|A', 'A', 0, 9999);
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    database::sqlite::Connection conn(db.GetRawDb(), false);
    MatchRatingAttributions ratings(conn);
    ratings.Insert(4, {.ratingKey = "2v2", .segment = "s", .ordinal = 1, .coverage = RatingCoverage::Open, .post = {RatingSideState::Estimated, 1200}});
    ratings.Insert(5, {.ratingKey = "2v2", .segment = "s", .ordinal = 2, .coverage = RatingCoverage::Open, .pendingOutcomeJson = R"({"v":1,"disappeared":false})", .post = {RatingSideState::Estimated, 1209}});
    ratings.Insert(6, {.ratingKey = "2v2", .segment = "s", .ordinal = 3, .coverage = RatingCoverage::Open, .pre = {RatingSideState::Estimated, 1209}, .post = {RatingSideState::Estimated, 1200}});
    const auto key = LifetimeMmrKey::View{"Steam|A", "best"};
    db.LifetimeHistory(key);
    ASSERT_TRUE(WaitForTestCondition([&] { return db.LifetimeMmrModel().Read().state == ReadState::Ready; }));
    const auto best = db.LifetimeHistory(key).value;
    ASSERT_EQ(best->records.size(), 6u);
    EXPECT_TRUE(best->records[0].guid.empty());
    EXPECT_TRUE(best->records[1].guid.empty());
    EXPECT_NE(best->records[0].matchId, best->records[1].matchId);
    EXPECT_EQ(best->ratings, (std::vector<float>{1200, 1200, 1200, 1200}));
    EXPECT_EQ(best->breakBefore, (std::vector<bool>{true, true, true, false}));
    db.LifetimeHistory({"Steam|A", "2v2"});
    ASSERT_TRUE(WaitForTestCondition([&] { return db.LifetimeMmrModel().Read().state == ReadState::Ready; }));
    const auto doubles = db.LifetimeHistory({"Steam|A", "2v2"}).value;
    EXPECT_EQ(doubles->ratings, (std::vector<float>{1200, 1200, 1200}));
    EXPECT_EQ(doubles->breakBefore, (std::vector<bool>{true, false, false}));
}

TEST_F(HistoryReadModels, DeltaSortingWorksWithAnActiveStatement) {
    database::sqlite::Connection conn(db.GetRawDb(), false);
    database::sqlite::Statement active(conn, "SELECT id FROM Matches ORDER BY id");
    ASSERT_TRUE(active.Step());

    int total = 0;
    std::vector<MatchRow> rows;
    db.QueryMatches({.account = "Steam|A", .limit = 1, .sort = MatchQuery::Sort::BiggestLoss}, rows, total);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(total, 2);
    EXPECT_EQ(rows.front().mmrDelta, -10);
    EXPECT_TRUE(active.Step());
}

TEST_F(HistoryReadModels, ANewerLegacyImportDoesNotMoveTheRatingUpgrade) {
    ASSERT_EQ(sqlite3_exec(db.GetRawDb(), R"(
        INSERT INTO Matches(id, timestamp, match_guid, gamemode, win, rating_generation)
        VALUES (3, '2026-01-03 00:00:00', 'upgrade', '2v2', 1, 'new-client'),
               (4, '2026-01-04 00:00:00', 'late-import', '2v2', 1, NULL);
        INSERT INTO MatchPlayers(id, match_id, primary_id, mmr)
        VALUES (10, 3, 'Steam|A', 800), (11, 4, 'Steam|A', 1195);
        INSERT INTO MatchRatingAttributions(player_row_id, rating_key, pre_state, post_state)
        VALUES (10, '2v2', 0, 0);
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    int total = 0;
    std::vector<MatchRow> rows;
    db.QueryMatches({.account = "Steam|A", .limit = 3}, rows, total);
    ASSERT_EQ(rows.size(), 3u);
    EXPECT_EQ(rows[0].matchGuid, "late-import");
    EXPECT_EQ(rows[0].mmrDelta, 5);
    EXPECT_EQ(rows[0].mmrDeltaStatus, HistoryRatingStatus::Legacy);
    EXPECT_FALSE(rows[0].beforeRatingUpgrade);
    EXPECT_EQ(rows[1].matchGuid, "upgrade");
    EXPECT_FALSE(rows[1].beforeRatingUpgrade);
    EXPECT_EQ(rows[2].matchGuid, "second");
    EXPECT_TRUE(rows[2].beforeRatingUpgrade);
}

TEST_F(HistoryReadModels, LegacyDeltaUsesStoredModeRatherThanPlaylist) {
    ASSERT_EQ(sqlite3_exec(db.GetRawDb(), R"(
        UPDATE Matches SET gamemode = '', playlist_id = CASE id WHEN 1 THEN 10 ELSE 11 END;
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    int total = 0;
    std::vector<MatchRow> rows;
    db.QueryMatches({.account = "Steam|A", .limit = 1, .sort = MatchQuery::Sort::BiggestLoss}, rows, total);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows.front().matchId, 2);
    EXPECT_EQ(rows.front().mmrDelta, -10);
    MatchDetail detail;
    ASSERT_TRUE(db.GetMatchDetail(2, detail, "Steam|A"));
    EXPECT_EQ(detail.mmrDelta, -10);
}

TEST_F(HistoryReadModels, StuckLegacyMatchSharesTheChangeToTheNextRealRatingByResult) {
    ASSERT_EQ(sqlite3_exec(db.GetRawDb(), R"(
        INSERT INTO Matches(id, timestamp, match_guid, gamemode, win, result_pending)
        VALUES (3, '2026-01-03 00:00:00', 'stuck', '2v2', 0, 1),
               (4, '2026-01-04 00:00:00', 'after-stuck', '2v2', 0, 0),
               (5, '2026-01-05 00:00:00', 'later', '2v2', 1, 0);
        INSERT INTO MatchPlayers(match_id, primary_id, name, team, mmr, mmr_estimated)
        VALUES (3, 'Steam|A', 'A', 0, 1190, 1), (4, 'Steam|A', 'A', 0, 1141, 0), (5, 'Steam|A', 'A', 0, 1165, 0);
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    const RecentMatchesKey::View recentKey{"Steam|A", 10};
    db.RecentHistory(recentKey);
    ASSERT_TRUE(WaitForTestCondition([&] { return db.RecentMatchesModel().Read().state == ReadState::Ready; }));
    const auto recent = db.RecentHistory(recentKey).value;
    ASSERT_EQ(recent->size(), 5u);
    const auto& stuck = (*recent)[2];
    EXPECT_EQ(stuck.matchId, 3);
    EXPECT_TRUE(stuck.pendingTrackerConfirmation);
    EXPECT_FALSE(stuck.hasScore);
    EXPECT_FALSE(stuck.win);
    EXPECT_EQ(stuck.mmr, 1165);
    EXPECT_EQ(stuck.mmrStatus, HistoryRatingStatus::Estimated);
    EXPECT_EQ(stuck.mmrDelta, -25);
    const auto& next = (*recent)[1];
    EXPECT_EQ(next.mmr, 1141);
    EXPECT_EQ(next.mmrStatus, HistoryRatingStatus::Legacy);
    EXPECT_EQ(next.mmrDelta, -24);
    EXPECT_EQ(next.mmrDeltaStatus, HistoryRatingStatus::Estimated);
    EXPECT_EQ((*recent)[0].mmrDelta, 24);
    EXPECT_EQ((*recent)[0].mmrDeltaStatus, HistoryRatingStatus::Legacy);

    MatchDetail detail;
    ASSERT_TRUE(db.GetMatchDetail(3, detail, "Steam|A"));
    EXPECT_FALSE(detail.win);
    EXPECT_EQ(detail.mmrBefore, 1190);
    EXPECT_EQ(detail.mmrBeforeStatus, HistoryRatingStatus::Legacy);
    EXPECT_EQ(detail.mmrAfter, 1165);
    EXPECT_EQ(detail.mmrAfterStatus, HistoryRatingStatus::Estimated);
    EXPECT_EQ(detail.mmrDelta, -25);
    EXPECT_EQ(detail.mmrDeltaStatus, HistoryRatingStatus::Estimated);

    int total = 0;
    std::vector<MatchRow> rows;
    db.QueryMatches({.account = "Steam|A", .limit = 10, .sort = MatchQuery::Sort::BiggestLoss}, rows, total);
    EXPECT_EQ(total, 4);
    ASSERT_EQ(rows.size(), 4u);
    EXPECT_EQ(rows[0].matchId, 4);
    EXPECT_EQ(rows[0].mmrBefore, 1165);
    EXPECT_EQ(rows[0].mmrDelta, -24);
    EXPECT_EQ(rows[0].mmrDeltaStatus, HistoryRatingStatus::Estimated);
    EXPECT_EQ(rows[1].matchId, 2);

    const LifetimeMmrKey::View lifetimeKey{"Steam|A", "2v2"};
    db.LifetimeHistory(lifetimeKey);
    ASSERT_TRUE(WaitForTestCondition([&] { return db.LifetimeMmrModel().Read().state == ReadState::Ready; }));
    const auto lifetime = db.LifetimeHistory(lifetimeKey).value;
    EXPECT_EQ(lifetime->ratings, (std::vector<float>{1200, 1190, 1165, 1141, 1165}));
    EXPECT_EQ(lifetime->breakBefore, (std::vector<bool>{true, false, false, false, false}));
    EXPECT_EQ(lifetime->estimated, (std::vector<bool>{false, false, true, false, false}));
    EXPECT_EQ(lifetime->legacy, (std::vector<bool>{true, true, true, true, true}));
    ASSERT_EQ(lifetime->deltas.size(), 5u);
    EXPECT_EQ(lifetime->deltas[2].value, -25);
    EXPECT_EQ(lifetime->deltas[3].value, -24);
    EXPECT_EQ(lifetime->deltas[3].status, HistoryRatingStatus::Estimated);
}

TEST_F(HistoryReadModels, StuckLegacyMatchWhosePlaceholderContradictsTheRatingsGetsTheRemainder) {
    ASSERT_EQ(sqlite3_exec(db.GetRawDb(), R"(
        INSERT INTO Matches(id, timestamp, match_guid, gamemode, win, result_pending)
        VALUES (10, '2026-02-01 00:00:00', 'c1', '3v3', 1, 0),
               (11, '2026-02-02 00:00:00', 'c2', '3v3', 1, 0),
               (12, '2026-02-03 00:00:00', 'c3', '3v3', 0, 0),
               (13, '2026-02-04 00:00:00', 'c4', '3v3', 1, 0),
               (14, '2026-02-05 00:00:00', 'stuck', '3v3', 0, 1),
               (15, '2026-02-06 00:00:00', 'after-stuck', '3v3', 1, 0);
        INSERT INTO MatchPlayers(match_id, primary_id, name, team, mmr)
        VALUES (10, 'Steam|C', 'C', 0, 1000), (11, 'Steam|C', 'C', 0, 1010), (12, 'Steam|C', 'C', 0, 1000),
               (13, 'Steam|C', 'C', 0, 1010), (14, 'Steam|C', 'C', 0, 1010), (15, 'Steam|C', 'C', 0, 1030);
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    const RecentMatchesKey::View recentKey{"Steam|C", 10};
    db.RecentHistory(recentKey);
    ASSERT_TRUE(WaitForTestCondition([&] { return db.RecentMatchesModel().Read().state == ReadState::Ready; }));
    const auto recent = db.RecentHistory(recentKey).value;
    ASSERT_EQ(recent->size(), 6u);
    EXPECT_EQ((*recent)[0].mmrDelta, 10);
    EXPECT_EQ((*recent)[1].matchId, 14);
    EXPECT_TRUE((*recent)[1].win);
    EXPECT_EQ((*recent)[1].mmr, 1020);
    EXPECT_EQ((*recent)[1].mmrDelta, 10);
}

TEST_F(HistoryReadModels, StuckLegacyMatchWithNoLaterRatingKeepsItsOwnPointWithoutAChange) {
    ASSERT_EQ(sqlite3_exec(db.GetRawDb(), R"(
        INSERT INTO Matches(id, timestamp, match_guid, gamemode, win, result_pending)
        VALUES (3, '2026-01-03 00:00:00', 'stuck', '2v2', 0, 1);
        INSERT INTO MatchPlayers(match_id, primary_id, name, team, mmr, mmr_estimated) VALUES (3, 'Steam|A', 'A', 0, 1190, 1);
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    const RecentMatchesKey::View recentKey{"Steam|A", 10};
    db.RecentHistory(recentKey);
    ASSERT_TRUE(WaitForTestCondition([&] { return db.RecentMatchesModel().Read().state == ReadState::Ready; }));
    const auto stuck = db.RecentHistory(recentKey).value->front();
    EXPECT_EQ(stuck.matchId, 3);
    EXPECT_TRUE(stuck.pendingTrackerConfirmation);
    EXPECT_FALSE(stuck.hasScore);
    EXPECT_EQ(stuck.mmr, 1190);
    EXPECT_EQ(stuck.mmrStatus, HistoryRatingStatus::Estimated);
    EXPECT_FALSE(stuck.mmrDelta);

    const LifetimeMmrKey::View lifetimeKey{"Steam|A", "2v2"};
    db.LifetimeHistory(lifetimeKey);
    ASSERT_TRUE(WaitForTestCondition([&] { return db.LifetimeMmrModel().Read().state == ReadState::Ready; }));
    const auto lifetime = db.LifetimeHistory(lifetimeKey).value;
    EXPECT_EQ(lifetime->ratings, (std::vector<float>{1200, 1190, 1190}));
    EXPECT_EQ(lifetime->statuses.back(), HistoryRatingStatus::Estimated);
    EXPECT_FALSE(lifetime->deltas.back().value);
}

TEST_F(HistoryReadModels, DeltaSortsKeepZeroAmongNumbersAndUnknownAfterThemAcrossPages) {
    ASSERT_EQ(sqlite3_exec(db.GetRawDb(), R"(
        INSERT INTO Matches(id, timestamp, rating_generation, rating_owner, rating_order, playlist_id, gamemode, win)
        VALUES (3, '2026-01-03 00:00:00', 'g', 'Steam|A', 1, 11, '2v2', 1),
               (4, '2026-01-04 00:00:00', 'g', 'Steam|A', 2, 11, '2v2', 1),
               (5, '2026-01-05 00:00:00', 'g', 'Steam|A', 3, 11, '2v2', 1);
        INSERT INTO MatchPlayers(id, match_id, primary_id, mmr)
        VALUES (10, 3, 'Steam|A', 800), (11, 4, 'Steam|A', 800), (12, 5, 'Steam|A', 800);
        INSERT INTO MatchRatingAttributions(player_row_id, rating_key, segment, ordinal, coverage,
                                            pre_state, pre_mmr, post_state, post_mmr, post_evidence_json)
        VALUES (10, '2v2', 's', 1, 1, 1, 1200, 1, 1200, NULL),
               (11, '2v2', 's', 2, 1, 1, 1200, 1, 1210, NULL),
               (12, '2v2', 's', 3, 1, 1, 1210, 2, 9999, '{}');
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    const auto check = [&](MatchQuery::Sort sort, std::array<int64_t, 5> order, std::array<int, 3> deltas) {
        MatchQuery query{.account = "Steam|A", .limit = 2, .sort = sort};
        std::vector<MatchRow> rows;
        int total = 0;
        for (query.offset = 0; query.offset < 6; query.offset += 2) {
            db.QueryMatches(query, rows, total);
            ASSERT_EQ(total, 5);
            ASSERT_EQ(rows.size(), query.offset == 4 ? 1u : 2u);
            for (size_t i = 0; i < rows.size(); ++i) {
                const auto position = static_cast<size_t>(query.offset) + i;
                EXPECT_EQ(rows[i].matchId, order[position]);
                if (position < deltas.size())
                    EXPECT_EQ(rows[i].mmrDelta, deltas[position]);
                else
                    EXPECT_FALSE(rows[i].mmrDelta);
            }
        }
        db.QueryMatches(query, rows, total);
        EXPECT_TRUE(rows.empty());
        EXPECT_EQ(total, 5);
    };
    check(MatchQuery::Sort::BiggestWin, {4, 3, 2, 5, 1}, {10, 0, -10});
    check(MatchQuery::Sort::BiggestLoss, {2, 3, 4, 5, 1}, {-10, 0, 10});
}

TEST(AcceptedHistoryOverlay, EvictsOldestFactsAtEachDisplayCap) {
    database::AcceptedHistoryOverlay overlay;
    database::HistoryOverlayInput input;
    const std::optional<database::repository::MatchRatingAttribution> noRating;
    std::vector<std::string> guids;
    guids.reserve(kPreviousGamesMaxLimit + 1);
    for (int i = 0; i <= kPreviousGamesMaxLimit; ++i) {
        guids.push_back("cap-" + std::to_string(i));
        input.captures.push_back({guids.back(), "Steam|A", 1000 + i, 11, true, 0, 0, {3, 1}, false, noRating});
    }
    overlay.Accept(input);
    const auto recent = overlay.Recent({"Steam|A", kPreviousGamesMaxLimit}, {});
    ASSERT_TRUE(recent.value);
    ASSERT_EQ(recent.value->size(), kPreviousGamesMaxLimit);
    EXPECT_EQ(recent.value->front().matchGuid, guids.back());
    EXPECT_EQ(recent.value->back().matchGuid, guids[1]);

    const auto lifetime = overlay.Lifetime({"Steam|A", "2v2"}, {});
    ASSERT_TRUE(lifetime.value);
    ASSERT_EQ(lifetime.value->records.size(), kVisibleLifetimeGraphMatches);
    EXPECT_EQ(lifetime.value->records.front().guid, guids[guids.size() - kVisibleLifetimeGraphMatches]);
    EXPECT_EQ(lifetime.value->records.back().guid, guids.back());
}
