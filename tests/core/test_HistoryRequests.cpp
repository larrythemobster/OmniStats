#include <gtest/gtest.h>

#include "../TestWait.hpp"
#include "database/DatabaseManager.hpp"

#include <array>
#include <future>

namespace {
    using namespace std::chrono_literals;
    using database::ReadState;

    struct QueryGate {
        struct Step {
            std::promise<void> entered;
            std::future<void> started = entered.get_future();
            TestReleaseGate resume;
        };
        std::array<Step, 2> steps;
        std::string_view needle;
        size_t index = 0;

        static int Trace(unsigned, void* context, void*, void* text) {
            auto& gate = *static_cast<QueryGate*>(context);
            if (gate.index < gate.steps.size() && std::string_view(static_cast<const char*>(text)).find(gate.needle) != std::string_view::npos) {
                auto& step = gate.steps[gate.index++];
                step.entered.set_value();
                step.resume.Wait();
            }
            return 0;
        }
    };

    class HistoryReadTest : public ::testing::Test {
      protected:
        void SetUp() override {
            ASSERT_TRUE(db.Initialize(":memory:"));
            database::sqlite::Connection connection(db.GetRawDb(), false);
            connection.Execute(R"(
                WITH RECURSIVE ids(id) AS (SELECT 1 UNION ALL SELECT id+1 FROM ids WHERE id<12)
                INSERT INTO Matches (id, timestamp, win, match_guid, gamemode)
                SELECT id, datetime('2026-01-01', '+' || id || ' minutes'), 1, 'a-' || id, '2v2' FROM ids;
                INSERT INTO Matches (id, timestamp, win, match_guid, gamemode)
                VALUES (13, '2026-01-02', 0, 'b-13', '1v1');
                INSERT INTO MatchPlayers (match_id, primary_id, name, team, mmr)
                SELECT id, 'Steam|A', 'A', 0, 1100 + id FROM Matches WHERE id <= 12;
                INSERT INTO MatchPlayers (match_id, primary_id, name, team, mmr)
                VALUES (13, 'Steam|B', 'B', 0, 900);
            )");
        }

        QueryGate gate;
        DatabaseManager db;
    };
}

TEST_F(HistoryReadTest, LifetimeLoadCannotPublishAcrossAccountReselection) {
    auto& lifetime = db.LifetimeMmrModel();
    const auto a = LifetimeMmrKey::View{"Steam|A", "2v2"};
    const auto b = LifetimeMmrKey::View{"Steam|B", "1v1"};
    lifetime.Use(a);
    ASSERT_TRUE(WaitForTestCondition([&] { return lifetime.Read().state == ReadState::Ready; }));
    const auto previous = lifetime.Read().value;
    ASSERT_EQ(previous->ratings.back(), 1112.0f);

    gate.needle = "ORDER BY Matches.timestamp ASC";
    ASSERT_EQ(sqlite3_trace_v2(db.GetRawDb(), SQLITE_TRACE_STMT, QueryGate::Trace, &gate), SQLITE_OK);
    const auto switching = lifetime.Use(b);
    const bool began = gate.steps[0].started.wait_for(3s) == std::future_status::ready;
    const auto returning = lifetime.Use(a);
    EXPECT_TRUE(gate.steps[0].resume.Release()) << "First lifetime MMR read gate timed out after 10 seconds";
    const bool restarted = gate.steps[1].started.wait_for(3s) == std::future_status::ready;
    const auto during = lifetime.Read();
    EXPECT_TRUE(gate.steps[1].resume.Release()) << "Second lifetime MMR read gate timed out after 10 seconds";

    ASSERT_TRUE(began && restarted);
    EXPECT_EQ(switching.state, ReadState::Loading);
    EXPECT_FALSE(switching.value);
    EXPECT_EQ(during.revision, returning.revision);
    EXPECT_EQ(during.state, ReadState::Loading);
    EXPECT_FALSE(during.value);
    ASSERT_TRUE(WaitForTestCondition([&] { return lifetime.Read().state == ReadState::Ready; }));
    const auto latest = lifetime.Read().value;
    ASSERT_EQ(latest->ratings.size(), 12u);
    EXPECT_EQ(latest->ratings.front(), 1101.0f);
    EXPECT_EQ(latest->ratings.back(), 1112.0f);
    EXPECT_EQ(previous->ratings, latest->ratings);
}

TEST_F(HistoryReadTest, RecentInvalidationDuringLoadKeepsTheLastReadyRows) {
    auto& recent = db.RecentMatchesModel();
    const auto key = RecentMatchesKey::View{"Steam|A", 10};
    recent.Use(key);
    ASSERT_TRUE(WaitForTestCondition([&] { return recent.Read().state == ReadState::Ready; }));
    const auto ready = recent.Read();
    ASSERT_EQ(ready.value->size(), 10u);
    EXPECT_EQ(ready.value->back().matchGuid, "a-3");
    recent.Invalidate(std::string_view{"Steam|B"});
    EXPECT_EQ(recent.Read().revision, ready.revision);

    gate.needle = "ORDER BY m.timestamp DESC";
    ASSERT_EQ(sqlite3_trace_v2(db.GetRawDb(), SQLITE_TRACE_STMT, QueryGate::Trace, &gate), SQLITE_OK);
    recent.Invalidate(std::string_view{"Steam|A"});
    const bool began = gate.steps[0].started.wait_for(3s) == std::future_status::ready;
    const auto refreshing = recent.Read();
    recent.InvalidateAll();
    EXPECT_TRUE(gate.steps[0].resume.Release()) << "First recent matches read gate timed out after 10 seconds";
    const bool restarted = gate.steps[1].started.wait_for(3s) == std::future_status::ready;
    const auto during = recent.Read();
    EXPECT_TRUE(gate.steps[1].resume.Release()) << "Second recent matches read gate timed out after 10 seconds";

    ASSERT_TRUE(began && restarted);
    EXPECT_EQ(refreshing.state, ReadState::Loading);
    EXPECT_EQ(refreshing.value, ready.value);
    EXPECT_EQ(during.revision, refreshing.revision);
    EXPECT_EQ(during.value, ready.value);
    ASSERT_TRUE(WaitForTestCondition([&] { return recent.Read().state == ReadState::Ready; }));
    EXPECT_EQ(recent.Read().value->front().matchGuid, "a-12");
    EXPECT_EQ(recent.Read().value->back().matchGuid, "a-3");

    const auto limitChanged = recent.Use(RecentMatchesKey::View{"Steam|A", 11});
    EXPECT_EQ(limitChanged.state, ReadState::Loading);
    EXPECT_FALSE(limitChanged.value);
    ASSERT_TRUE(WaitForTestCondition([&] { return recent.Read().state == ReadState::Ready; }));
    ASSERT_EQ(recent.Read().value->size(), 11u);
    EXPECT_EQ(recent.Read().value->back().matchGuid, "a-2");
}

TEST_F(HistoryReadTest, SqlFailuresRetryAndEmptyQueriesSucceed) {
    database::sqlite::Connection connection(db.GetRawDb(), false);
    connection.Execute("ALTER TABLE MatchPlayers RENAME COLUMN mmr_estimated TO broken;");
    auto& recent = db.RecentMatchesModel();
    auto& lifetime = db.LifetimeMmrModel();
    const auto recentKey = RecentMatchesKey::View{"Steam|A", 10};
    const auto lifetimeKey = LifetimeMmrKey::View{"Steam|A", "2v2"};
    recent.Use(recentKey);
    lifetime.Use(lifetimeKey);
    ASSERT_TRUE(WaitForTestCondition([&] {
        return recent.Read().state == ReadState::Failed && lifetime.Read().state == ReadState::Failed;
    }));
    EXPECT_FALSE(recent.Read().value);
    EXPECT_FALSE(lifetime.Read().value);

    connection.Execute("ALTER TABLE MatchPlayers RENAME COLUMN broken TO mmr_estimated;");
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto rows = recent.Use(recentKey);
        const auto graph = lifetime.Use(lifetimeKey);
        return rows.state == ReadState::Ready && graph.state == ReadState::Ready;
    }));
    ASSERT_EQ(recent.Read().value->size(), 10u);
    EXPECT_EQ(recent.Read().value->front().matchGuid, "a-12");
    EXPECT_EQ(lifetime.Read().value->ratings.back(), 1112.0f);

    recent.Use(RecentMatchesKey::View{"Steam|no-matches", 10});
    lifetime.Use(LifetimeMmrKey::View{"Steam|no-matches", "2v2"});
    ASSERT_TRUE(WaitForTestCondition([&] {
        return recent.Read().state == ReadState::Ready && lifetime.Read().state == ReadState::Ready;
    }));
    EXPECT_TRUE(recent.Read().value->empty());
    EXPECT_TRUE(lifetime.Read().value->ratings.empty());
}
