#include <gtest/gtest.h>

#include <future>

#include "core/session/SessionCore.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "core/state/SessionState.hpp"
#include "database/DatabaseManager.hpp"
#include "network/mmr/MmrService.hpp"

namespace {
    using namespace std::chrono_literals;
    constexpr auto kLocalId = "Steam|76561198000000001";
    constexpr auto kGuid = "session-core-ordering";
    constexpr SessionTimestamp kStamp{std::chrono::steady_clock::time_point{1s},
                                      std::chrono::system_clock::time_point{1700000000s}};

    class SessionCoreOrdering : public ::testing::Test {
      protected:
        void SetUp() override {
            ASSERT_TRUE(db->Initialize(":memory:"));
            state->liveMatch->Update([](MatchState& match) {
                match.myPrimaryId = kLocalId;
                match.roster[kLocalId] = PlayerData{.primaryId = kLocalId,
                                                    .name = "Hero",
                                                    .team = 0,
                                                    .mmr = 1200,
                                                    .playlists = {{"1v1", 1200}},
                                                    .playlistMatches = {{"1v1", 50}}};
            });
        }

        SideEffects Process(SessionMessage::Payload message) {
            return core.Process({std::move(message), kStamp});
        }

        void Route(SideEffects effects) {
            EffectRouter::Route(std::move(effects), db, nullptr, mmr, nullptr, state);
        }

        void StartMatch() {
            const auto update = TelemetryEvents::ParseWireLine(R"({"Event":"UpdateState","Data":{
                "Game":{"Arena":"stadium_p","PlaylistId":10,"Teams":[{"TeamNum":0,"Score":2},{"TeamNum":1,"Score":2}]},
                "Players":[{"PrimaryId":"Steam|76561198000000001","Name":"Hero","TeamNum":0},
                           {"PrimaryId":"Epic|opponent","Name":"Opponent","TeamNum":1}]}})");
            ASSERT_TRUE(update);
            Route(Process(TelemetryEvents::MatchCreatedEvent{kGuid}));
            Route(Process(*update));
            Route(Process(TelemetryEvents::RoundStartedEvent{kGuid}));
        }

        SideEffects Destroy() {
            return Process(TelemetryEvents::MatchDestroyedEvent{.matchGuid = kGuid});
        }
        SideEffects End() {
            return Process(TelemetryEvents::MatchEndedEvent{.matchGuid = kGuid, .winnerTeam = 0});
        }
        SideEffects Confirm() {
            return Process(DestroyedMatchConfirmed{kGuid, true, {{kGuid, kLocalId, 1209, false}}});
        }

        void ExpectSavedRating(int rating) {
            db->StopAndDrain();
            sqlite3_stmt* stmt = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(db->GetRawDb(), R"(
                SELECT p.mmr, p.mmr_estimated FROM MatchPlayers p JOIN Matches m ON m.id = p.match_id
                WHERE p.primary_id = ? AND m.match_guid = ? AND m.result_pending = 0
            )",
                                         -1, &stmt, nullptr),
                      SQLITE_OK);
            const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(stmt, sqlite3_finalize);
            sqlite3_bind_text(stmt, 1, kLocalId, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 2, kGuid, -1, SQLITE_STATIC);
            ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
            EXPECT_EQ(sqlite3_column_int(stmt, 0), rating);
            EXPECT_EQ(sqlite3_column_int(stmt, 1), 0);
            EXPECT_EQ(sqlite3_step(stmt), SQLITE_DONE);
        }

        std::shared_ptr<SessionState> state = std::make_shared<SessionState>();
        std::shared_ptr<DatabaseManager> db = std::make_shared<DatabaseManager>();
        std::shared_ptr<MmrService> mmr = std::make_shared<MmrService>(state, db);
        SessionCore core{*state};
    };
}

TEST_F(SessionCoreOrdering, OrdinaryRankResultArrivesBeforeInsertCompletes) {
    struct Gate {
        std::promise<void> entered;
        std::promise<void> release;
        std::shared_future<void> open = release.get_future().share();
    } gate;
    ASSERT_EQ(sqlite3_create_function_v2(db->GetRawDb(), "hold_insert", 0, SQLITE_UTF8, &gate, [](sqlite3_context* ctx, int, sqlite3_value**) {
            auto& gate = *static_cast<Gate*>(sqlite3_user_data(ctx));
            gate.entered.set_value();
            if (gate.open.wait_for(2s) != std::future_status::ready) sqlite3_result_error(ctx, "test gate timed out", -1); }, nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db->GetRawDb(),
                           "CREATE TEMP TRIGGER block_match_insert BEFORE INSERT ON Matches BEGIN SELECT hold_insert(); END;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    StartMatch();
    Route(End());
    EXPECT_EQ(gate.entered.get_future().wait_for(2s), std::future_status::ready);
    EXPECT_TRUE(mmr->ProcessPostMatchResponse(kGuid, 1209, 51));
    gate.release.set_value();
    ExpectSavedRating(1209);
}

TEST_F(SessionCoreOrdering, ConfirmationBeforeDestroyCannotFinalizeLiveMatch) {
    StartMatch();
    auto early = Confirm();
    EXPECT_FALSE(early.saveMatch);
    ASSERT_EQ(early.ratingUpdates.size(), 1u);
    EXPECT_EQ(early.ratingUpdates.front().matchGuid, kGuid);
    Route(std::move(early));
    EXPECT_FALSE(state->liveMatch->GetSnapshot()->matchFinalized);
    auto destroyed = Destroy();
    EXPECT_TRUE(destroyed.pendingDestroyedMatch);
    EXPECT_FALSE(destroyed.provisionalSaveSnapshot);
    Route(std::move(destroyed));
    Route(Confirm());
    ExpectSavedRating(1209);
}

TEST_F(SessionCoreOrdering, ConfirmationSavesCaptureBeforeRatingAndSuppressesLateMatchEnded) {
    StartMatch();
    auto destroyed = Destroy();
    ASSERT_TRUE(destroyed.pendingDestroyedMatch);
    EXPECT_FALSE(destroyed.provisionalSaveSnapshot);
    Route(std::move(destroyed));
    Route(Confirm());
    EXPECT_FALSE(End().saveMatch);
    ExpectSavedRating(1209);
}

TEST_F(SessionCoreOrdering, MatchEndedSavesCaptureBeforeConfirmationRating) {
    StartMatch();
    auto destroyed = Destroy();
    ASSERT_TRUE(destroyed.pendingDestroyedMatch);
    EXPECT_FALSE(destroyed.provisionalSaveSnapshot);
    Route(std::move(destroyed));
    Route(End());
    auto confirmation = Confirm();
    EXPECT_FALSE(confirmation.saveMatch);
    Route(std::move(confirmation));
    ExpectSavedRating(1209);
}
