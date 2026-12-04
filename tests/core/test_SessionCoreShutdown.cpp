#include <gtest/gtest.h>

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
        state.liveMatch->Update([](MatchState& match) {
            match.myPrimaryId = kMe;
            match.roster[kMe] = PlayerData{.primaryId = kMe, .name = "Hero", .team = 0, .playlists = {{"1v1", 1200}}, .playlistMatches = {{"1v1", 50}}};
        });
    }
}

TEST(SessionCoreShutdown, DrainsAcceptedMessagesAndSkipsOptionalEffects) {
    auto state = std::make_shared<SessionState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    auto discord = std::make_shared<PausedPresence>(state);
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

TEST(SessionCoreShutdown, RejectsDestroyedConfirmationFromInFlightRankFetch) {
    TrackerConfig config;
    auto state = std::make_shared<SessionState>();
    auto tracker = std::make_shared<PausedRank>();
    MmrTimings timings;
    timings.postMatchInitialDelay = 0ms;
    auto mmr = std::make_shared<MmrService>(state, nullptr, nullptr, nullptr, tracker, timings);
    SessionCoreThread core(state, nullptr, nullptr, mmr);
    const auto& mailbox = core.Mailbox();
    mmr->SetDestroyedMatchConfirmationCallback([mailbox](DestroyedMatchConfirmed confirmation) {
        EXPECT_FALSE(mailbox->Post(std::move(confirmation)));
    });
    SeedBaseline(*state);
    SessionCore start(*state);
    for (SessionMessage::Payload event : {SessionMessage::Payload{TelemetryEvents::MatchCreatedEvent{kGuid}},
                                          SessionMessage::Payload{StateSample()},
                                          SessionMessage::Payload{TelemetryEvents::RoundStartedEvent{kGuid}}}) {
        start.Process({std::move(event), SessionTimestamp::Now()});
    }
    auto destroyed = start.Process({TelemetryEvents::MatchDestroyedEvent{.matchGuid = kGuid}, SessionTimestamp::Now()});
    ASSERT_TRUE(destroyed.pendingDestroyedMatch);
    mmr->EnqueuePendingDestroyedMatch(*destroyed.pendingDestroyedMatch);
    core.Start();
    mmr->Start();
    EXPECT_EQ(tracker->gate.entered.get_future().wait_for(2s), std::future_status::ready);
    core.Stop();
    const auto liveAtCutoff = state->liveMatch->GetSnapshot();
    const auto historyAtCutoff = state->history.GetSnapshot();
    tracker->gate.release.set_value();
    mmr->Stop();
    const auto snap = state->liveMatch->GetSnapshot();
    EXPECT_EQ(snap, liveAtCutoff);
    EXPECT_EQ(state->history.GetSnapshot(), historyAtCutoff);
    EXPECT_FALSE(snap->matchFinalized);
    EXPECT_FALSE(snap->showMatchSummary);
    EXPECT_EQ(snap->sessionTotals.wins, 0);
    EXPECT_EQ(mailbox->GetMetrics().rejectedPosts, 1u);
}

TEST(SessionCoreStress, TelemetryBurstBehindSlowEffectPreservesEverySample) {
    constexpr int kBurst = 1024;
    auto state = std::make_shared<SessionState>();
    auto discord = std::make_shared<PausedPresence>(state);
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

class SessionCoreReconciliationTest : public ::testing::Test {
  protected:
    static void PauseReconciliation(MmrService& mmr, Gate& gate) {
        mmr.m_reconciliationEntered = [&gate] { gate.Pause(); };
    }
};

TEST_F(SessionCoreReconciliationTest, CoreDoesNotHoldStoreLocksWhileWaitingForRankReconciliation) {
    TrackerConfig config;
    auto state = std::make_shared<SessionState>();
    auto discord = std::make_shared<PausedPresence>(state);
    auto mmr = std::make_shared<MmrService>(state);
    SeedBaseline(*state);
    SessionCore start(*state);
    start.Process({TelemetryEvents::MatchCreatedEvent{kGuid}, SessionTimestamp::Now()});
    mmr->EnqueuePostMatch(kMe, "Hero", "previous-match", "1v1", 1200, 50, true, true);
    Gate applyingRank;
    PauseReconciliation(*mmr, applyingRank);
    std::jthread rank([&] { EXPECT_TRUE(mmr->ProcessPostMatchResponse("previous-match", 1209, 51)); });
    EXPECT_EQ(applyingRank.entered.get_future().wait_for(2s), std::future_status::ready);

    SessionCoreThread core(state, nullptr, discord, mmr);
    const auto& mailbox = core.Mailbox();
    core.Start();
    EXPECT_TRUE(mailbox->Post(StateSample()));
    EXPECT_EQ(discord->first.entered.get_future().wait_for(2s), std::future_status::ready);
    const auto before = state->liveMatch->GetSnapshot();
    EXPECT_EQ(before->matchGuid, kGuid);
    EXPECT_EQ(before->score[0], 2);
    EXPECT_TRUE(mmr->PlaylistMatchPoints("1v1").empty());
    discord->first.release.set_value();
    EXPECT_TRUE(mailbox->Post(StateSample(3)));
    applyingRank.release.set_value();
    EXPECT_EQ(discord->next.get_future().wait_for(2s), std::future_status::ready);
    rank.join();
    core.Stop();
    EXPECT_EQ(state->liveMatch->GetSnapshot()->score[0], 3);
    const auto points = mmr->PlaylistMatchPoints("1v1");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].mmr, 1209);
    EXPECT_TRUE(points[0].trackerCovered);
}
