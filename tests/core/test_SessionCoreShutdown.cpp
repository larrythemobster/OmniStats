#include <gtest/gtest.h>
#include "../LiveMatchStoreTestAccess.hpp"

#include <future>

#include "core/session/SessionCore.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "core/state/SessionState.hpp"
#include "database/DatabaseManager.hpp"
#include "network/DiscordManager.hpp"
#include "network/mmr/MmrService.hpp"

namespace {
    using namespace std::chrono_literals;
    constexpr auto kMe = "Steam|76561198000000001";
    constexpr auto kGuid = "session-core-shutdown";

    struct Gate {
        std::promise<void> entered;
        std::promise<void> release;
        std::shared_future<void> open = release.get_future().share();

        void Pause() {
            entered.set_value();
            EXPECT_EQ(open.wait_for(3s), std::future_status::ready);
        }
    };

    class PausedPresence final : public DiscordManager {
      public:
        using DiscordManager::DiscordManager;
        void PushPresenceUpdate(const DiscordPresenceSnapshot&) override {
            if (++pushes == 1) first.Push();
            if (pushes == 2) next.set_value();
        }

        struct FirstPush : Gate {
            void Push() {
                Pause();
            }
        } first;
        std::promise<void> next;
        int pushes = 0;
    };

    class PausedRank final : public ITrackerRankProvider {
      public:
        TrackerFetchResult FetchProfile(const MMRRequest&) override {
            gate.Pause();
            TrackerFetchResult result{.success = true};
            result.profile.playlistMMRs["1v1"] = 1209;
            result.profile.playlistMatches["1v1"] = 51;
            return result;
        }
        Gate gate;
    };

    class TrackerConfig {
      public:
        TrackerConfig() {
            Config::Update([](ConfigData& config) {
                config.enable_mmr_tracking = true;
                config.custom_api_enabled = false;
            },
                           false);
        }
        ~TrackerConfig() {
            Config::Update([this](ConfigData& config) { config = original; }, false);
        }

      private:
        ConfigData original = Config::Read();
    };

    TelemetryEvents::UpdateStateEvent StateSample(int score = 2) {
        return {.arena = "stadium_p", .matchGuid = kGuid, .playlistId = 10, .teamScores = {score, 2}, .hasTeamScores = true, .teamScorePresent = {true, true}, .players = {{.primaryId = kMe, .name = "Hero", .team = 0}, {.primaryId = "Epic|opponent", .name = "Opponent", .team = 1}}};
    }

    void SeedBaseline(SessionState& state) {
        LiveMatchStoreTestAccess::Update(*state.liveMatch, [](MatchState& match) {
            match.myPrimaryId = kMe;
            match.roster[kMe] = PlayerData{.primaryId = kMe, .name = "Hero", .team = 0, .playlists = {{"1v1", 1200}}, .playlistMatches = {{"1v1", 50}}};
        });
    }
}

TEST(SessionCoreShutdown, DrainsAcceptedMessagesAndSkipsOptionalEffects) {
    auto state = std::make_shared<SessionState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    auto discord = std::make_shared<PausedPresence>();
    SessionCoreThread core(state, db, discord);
    const auto& mailbox = core.Mailbox();
    core.Start();
    EXPECT_TRUE(mailbox->Post(TelemetryDisconnected{}));
    EXPECT_EQ(discord->first.entered.get_future().wait_for(2s), std::future_status::ready);
    SeedBaseline(*state);
    EXPECT_TRUE(mailbox->Post(TelemetryEvents::MatchCreatedEvent{kGuid}));
    EXPECT_TRUE(mailbox->Post(StateSample(3)));
    EXPECT_TRUE(mailbox->Post(TelemetryEvents::RoundStartedEvent{kGuid}));
    EXPECT_TRUE(mailbox->Post(TelemetryEvents::MatchEndedEvent{.matchGuid = kGuid, .winnerTeam = 0}));
    mailbox->Close();
    EXPECT_FALSE(mailbox->Post(TelemetryEvents::MatchCreatedEvent{"past-cutoff"}));
    discord->first.release.set_value();
    core.Stop();
    core.Stop();
    db->StopAndDrain();
    EXPECT_EQ(discord->pushes, 1);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->sessionTotals.wins, 1);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->matchGuid, kGuid);
    sqlite3_stmt* stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db->GetRawDb(), "SELECT match_guid, win FROM Matches", -1, &stmt, nullptr), SQLITE_OK);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(stmt, sqlite3_finalize);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0)), kGuid);
    EXPECT_EQ(sqlite3_column_int(stmt, 1), 1);
    EXPECT_EQ(sqlite3_step(stmt), SQLITE_DONE);
    EXPECT_EQ(mailbox->GetMetrics().rejectedPosts, 1u);
}

TEST(SessionHistoryDeletion, WaitsForEarlierWritesAndDoesNotResaveOnDisconnect) {
    TrackerConfig config;
    Config::Update([](ConfigData& c) {
        c.last_primary_id = kMe;
        c.known_primary_ids = {kMe};
        c.reset_session_on_close = true;
    },
                   false);
    auto state = std::make_shared<SessionState>();
    SeedBaseline(*state);
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    SessionCoreThread core(state, db);
    const auto& mailbox = core.Mailbox();
    core.Start();
    const auto postMatch = [&] {
        ASSERT_TRUE(mailbox->Post(TelemetryEvents::MatchCreatedEvent{kGuid}));
        ASSERT_TRUE(mailbox->Post(StateSample(3)));
        ASSERT_TRUE(mailbox->Post(TelemetryEvents::RoundStartedEvent{kGuid}));
        ASSERT_TRUE(mailbox->Post(TelemetryEvents::MatchEndedEvent{.matchGuid = kGuid, .winnerTeam = 0}));
    };
    postMatch();
    ASSERT_TRUE(mailbox->Post(TelemetryDisconnected{false}));
    const auto error = mailbox->DeleteLocalHistory();
    ASSERT_TRUE(error.empty()) << error;
    const auto cleared = state->liveMatch->GetSnapshot();
    EXPECT_FALSE(cleared->lastSessionRecap.valid);
    EXPECT_TRUE(cleared->myPrimaryId.empty());
    EXPECT_TRUE(Config::Read().known_primary_ids.empty());
    EXPECT_TRUE(Config::Read().last_primary_id.empty());

    postMatch();
    ASSERT_TRUE(mailbox->Post(TelemetryDisconnected{false}));
    core.Stop();
    db->StopAndDrain();
    EXPECT_FALSE(state->liveMatch->GetSnapshot()->lastSessionRecap.valid);
    EXPECT_TRUE(db->ListSessions(kMe).empty());
    sqlite3_stmt* stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db->GetRawDb(), "SELECT COUNT(*) FROM Matches", -1, &stmt, nullptr), SQLITE_OK);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> rows(stmt, sqlite3_finalize);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int(stmt, 0), 0);
}

TEST(SessionHistoryDeletion, TransactionFailurePreservesIdentityAndLiveMatches) {
    TrackerConfig config;
    Config::Update([](ConfigData& c) { c.last_primary_id = kMe; }, false);
    auto state = std::make_shared<SessionState>();
    SeedBaseline(*state);
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    ASSERT_EQ(sqlite3_exec(db->GetRawDb(), R"(
        CREATE TRIGGER reject_deletion BEFORE DELETE ON Matches
        BEGIN SELECT RAISE(ABORT, 'deletion refused'); END;
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    SessionCoreThread core(state, db);
    const auto& mailbox = core.Mailbox();
    core.Start();
    ASSERT_TRUE(mailbox->Post(TelemetryEvents::MatchCreatedEvent{kGuid}));
    ASSERT_TRUE(mailbox->Post(StateSample(3)));
    ASSERT_TRUE(mailbox->Post(TelemetryEvents::RoundStartedEvent{kGuid}));
    ASSERT_TRUE(mailbox->Post(TelemetryEvents::MatchEndedEvent{.matchGuid = kGuid, .winnerTeam = 0}));
    EXPECT_FALSE(mailbox->DeleteLocalHistory().empty());
    const auto live = state->liveMatch->GetSnapshot();
    EXPECT_EQ(live->myPrimaryId, kMe);
    EXPECT_EQ(live->sessionTotals.wins, 1);
    EXPECT_EQ(live->sessionMatchGuids, std::vector<std::string>{kGuid});
    EXPECT_EQ(Config::Read().last_primary_id, kMe);
}

TEST(SessionCoreShutdown, StopsBeforeStartAndCannotReopen) {
    auto state = std::make_shared<SessionState>();
    SessionCoreThread core(state);
    core.Stop();
    core.Stop();
    core.Start();
    EXPECT_FALSE(core.Mailbox()->Post(TelemetryEvents::MatchCreatedEvent{kGuid}));
    EXPECT_EQ(core.Mailbox()->GetMetrics().rejectedPosts, 1u);
    EXPECT_TRUE(state->liveMatch->GetSnapshot()->matchGuid.empty());
}
TEST(SessionCoreShutdown, RejectsResultFromInFlightRankFetch) {
    TrackerConfig config;
    auto state = std::make_shared<SessionState>();
    auto tracker = std::make_shared<PausedRank>();
    MmrTimings timings;
    timings.postMatchInitialDelay = 0ms;
    auto mmr = std::make_shared<MmrService>(state->liveMatch, nullptr, nullptr, tracker, timings);
    SessionCoreThread core(state, nullptr, nullptr, mmr);
    const auto& mailbox = core.Mailbox();
    SeedBaseline(*state);
    EXPECT_TRUE(mailbox->Post(TelemetryEvents::MatchCreatedEvent{kGuid}));
    EXPECT_TRUE(mailbox->Post(StateSample()));
    EXPECT_TRUE(mailbox->Post(TelemetryEvents::RoundStartedEvent{kGuid}));
    EXPECT_TRUE(mailbox->Post(TelemetryEvents::MatchDestroyedEvent{.matchGuid = kGuid}));
    core.Start();
    mmr->Start();
    EXPECT_EQ(tracker->gate.entered.get_future().wait_for(2s), std::future_status::ready);
    core.Stop();
    const auto liveAtCutoff = state->liveMatch->GetSnapshot();
    const auto graphAtCutoff = liveAtCutoff->sessionGraph;
    tracker->gate.release.set_value();
    mmr->Stop();
    const auto snap = state->liveMatch->GetSnapshot();
    EXPECT_EQ(snap, liveAtCutoff);
    EXPECT_EQ(snap->sessionGraph, graphAtCutoff);
    EXPECT_FALSE(snap->matchFinalized);
    EXPECT_EQ(snap->summarySequence, 0u);
    EXPECT_EQ(snap->sessionTotals.wins, 0);
    EXPECT_EQ(mailbox->GetMetrics().rejectedPosts, 1u);
}

TEST(SessionCoreShutdown, StaleResultWithRetriesDoesNotEstimateDuringDrain) {
    SessionState state;
    SeedBaseline(state);
    SessionCore core(state);
    auto process = [&](SessionMessage::Payload payload, bool draining = false) {
        return core.Process({std::move(payload), SessionTimestamp::Now()}, draining);
    };
    process(TelemetryEvents::MatchCreatedEvent{kGuid});
    process(StateSample(3));
    process(TelemetryEvents::RoundStartedEvent{kGuid});
    const auto ended = process(TelemetryEvents::MatchEndedEvent{.matchGuid = kGuid, .winnerTeam = 0});
    ASSERT_TRUE(ended.fetchPostMatch);
    ASSERT_GT(ended.fetchPostMatch->retriesRemaining, 0);
    const auto graph = state.liveMatch->GetSnapshot()->sessionGraph;
    const auto drained = process(PostMatchResult{*ended.fetchPostMatch, 1200, 50, NormalizedProfileResult{}}, true);
    EXPECT_FALSE(drained.retryPostMatch);
    EXPECT_TRUE(drained.ratingSpans.empty());
    EXPECT_FALSE(drained.updateSession);
    EXPECT_EQ(state.liveMatch->GetSnapshot()->sessionGraph, graph);
}

TEST(SessionCoreStress, TelemetryBurstBehindSlowEffectPreservesEverySample) {
    constexpr int kBurst = 1024;
    auto state = std::make_shared<SessionState>();
    auto discord = std::make_shared<PausedPresence>();
    SessionCoreThread core(state, nullptr, discord);
    const auto& mailbox = core.Mailbox();
    core.Start();
    EXPECT_TRUE(mailbox->Post(TelemetryDisconnected{}));
    EXPECT_EQ(discord->first.entered.get_future().wait_for(2s), std::future_status::ready);
    SeedBaseline(*state);
    EXPECT_TRUE(mailbox->Post(TelemetryEvents::MatchCreatedEvent{kGuid}));
    for (int score = 0; score < kBurst; ++score)
        EXPECT_TRUE(mailbox->Post(StateSample(score)));
    const auto backlog = mailbox->GetMetrics();
    discord->first.release.set_value();
    core.Stop();
    const auto drained = mailbox->GetMetrics();
    const auto updateType = TelemetryEvents::TelemetryEvent{TelemetryEvents::UpdateStateEvent{}}.index();
    EXPECT_EQ(backlog.depth, kBurst + 1u);
    EXPECT_EQ(drained.depth, 0u);
    EXPECT_EQ(drained.queuedBytes, 0u);
    EXPECT_EQ(drained.messages[updateType].count, kBurst);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->score[0], kBurst - 1);
    RecordProperty("peak_depth", drained.peakDepth);
    RecordProperty("peak_bytes", drained.peakQueuedBytes);
    RecordProperty("peak_oldest_us", std::chrono::duration_cast<std::chrono::microseconds>(drained.peakOldestAge).count());
    RecordProperty("max_update_us", std::chrono::duration_cast<std::chrono::microseconds>(drained.messages[updateType].max).count());
    RecordProperty("max_presence_us", std::chrono::duration_cast<std::chrono::microseconds>(drained.effects[EffectRouter::Discord].max).count());
}
