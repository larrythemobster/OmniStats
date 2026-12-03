#include <gtest/gtest.h>

#include "../TestWait.hpp"
#include "database/DatabaseManager.hpp"
#include "TempDirectory.hpp"

#include <array>
#include <future>
#include <latch>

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

        DatabaseManager db{nullptr};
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
                gate.release.wait();
                return 0; }, this);
        }

        ~PauseReads() {
            sqlite3_trace_v2(m_conn, 0, nullptr, nullptr);
        }

        struct Gate {
            std::promise<void> entered;
            std::future<void> started = entered.get_future();
            std::latch release{1};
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
    reads.gates[0].release.count_down();
    const bool restarted = reads.gates[1].started.wait_for(3s) == std::future_status::ready;
    const auto during = page.Read();
    reads.gates[1].release.count_down();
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
    PauseReads reads(db.GetRawDb(), "WHERE id = ?1;");
    detail.Use({1, "Steam|A"});
    const bool began = reads.gates[0].started.wait_for(3s) == std::future_status::ready;
    detail.Use({2, "Steam|A"});
    const auto selected = detail.Use({std::string("second"), "Steam|B"});
    reads.gates[0].release.count_down();
    const bool restarted = reads.gates[1].started.wait_for(3s) == std::future_status::ready;
    const auto during = detail.Read();
    reads.gates[1].release.count_down();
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
    match.myPrimaryId = "Steam|A";
    match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .team = 0, .mmr = 1225};

    PauseReads reads(db.GetRawDb(), "WITH AccountMatches");
    db.SaveMatch(match);
    const bool reloading = reads.gates[0].started.wait_for(3s) == std::future_status::ready;
    const auto duringPage = page.Read();
    const auto duringDetail = detail.Read();
    reads.gates[0].release.count_down();
    reads.gates[1].release.count_down();
    ASSERT_TRUE(reloading);
    EXPECT_EQ(duringPage.state, ReadState::Loading);
    EXPECT_EQ(duringPage.value, oldPage);
    EXPECT_EQ(duringDetail.state, ReadState::Loading);
    EXPECT_EQ(duringDetail.value, oldDetail);
    ASSERT_TRUE(WaitForTestCondition([&] { return page.Read().state == ReadState::Ready && detail.Read().state == ReadState::Ready; }));
    ASSERT_EQ(page.Read().value->rows.size(), 3u);
    EXPECT_EQ(page.Read().value->rows[1].matchGuid, "inserted-between");
    EXPECT_EQ(detail.Read().value->matchGuid, "second");
    EXPECT_EQ(detail.Read().value->mmrBefore, 1225);
}

TEST_F(HistoryReadModels, MmrAndReplayLinksReloadBothSlotsButUploadStatusDoesNot) {
    auto& page = db.MatchPageModel();
    auto& detail = db.MatchDetailModel();
    page.Use({MatchQuery{.account = "Steam|A"}});
    detail.Use({2, "Steam|A"});
    const auto ready = [&] { return page.Read().state == ReadState::Ready && detail.Read().state == ReadState::Ready; };
    ASSERT_TRUE(WaitForTestCondition(ready));

    ASSERT_TRUE(db.UpdateMatchPlayerMmr("second", "Steam|A", 1195));
    ASSERT_TRUE(WaitForTestCondition(ready));
    ASSERT_EQ(page.Read().value->rows.front().mmrDelta, -5);
    EXPECT_EQ(detail.Read().value->mmrDelta, -5);

    const auto pageRevision = page.Read().revision;
    const auto detailRevision = detail.Read().revision;
    ASSERT_TRUE(db.RecordDiscoveredReplay("second.replay", "second.replay", "second"));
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

TEST_F(HistoryReadModels, PendingMatchInsertAndVoidReloadOnlyDetailsUntilConfirmation) {
    auto& page = db.MatchPageModel();
    auto& detail = db.MatchDetailModel();
    const MatchDetailKey detailKey{std::string("pending"), "Steam|A"};
    page.Use({MatchQuery{.account = "Steam|A"}});
    detail.Use(detailKey);
    const auto ready = [&] { return page.Read().state == ReadState::Ready && detail.Read().state == ReadState::Ready; };
    ASSERT_TRUE(WaitForTestCondition(ready));
    const auto initialPage = page.Read().value;

    MatchSaveSnapshot match;
    match.matchGuid = "pending";
    match.arenaName = "DFH Stadium";
    match.playlistId = 11;
    match.myTeam = match.winnerTeam = 0;
    match.validResult = match.resultPending = true;
    match.endedAtUnixMs = 1'767'268'800'000LL;
    match.myPrimaryId = "Steam|A";
    match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .team = 0, .mmr = 1225};
    db.SaveMatch(match);
    ASSERT_TRUE(WaitForTestCondition(ready));
    EXPECT_EQ(page.Read().value, initialPage);
    EXPECT_TRUE(detail.Read().value->found);

    match.resultPending = match.validResult = false;
    db.SaveMatch(match);
    ASSERT_TRUE(WaitForTestCondition(ready));
    EXPECT_EQ(page.Read().value, initialPage);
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
        DatabaseManager source{nullptr};
        ASSERT_TRUE(source.Initialize(path));
        ASSERT_TRUE(source.RecordDiscoveredReplay("import.replay", "import.replay", "second"));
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
