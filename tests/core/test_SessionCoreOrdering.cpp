#include <gtest/gtest.h>
#include "../LiveMatchStoreTestAccess.hpp"

#include <future>
#include <latch>

#include "core/session/SessionCore.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "core/state/SessionState.hpp"
#include "database/DatabaseManager.hpp"
#include "network/mmr/MmrService.hpp"
#include "../network/ScriptedRanks.hpp"

namespace {
    using namespace std::chrono_literals;
    constexpr auto kLocalId = "Steam|76561198000000001";
    constexpr auto kGuid = "session-core-ordering";
    constexpr SessionTimestamp kStamp{std::chrono::steady_clock::time_point{1s},
                                      std::chrono::system_clock::time_point{1700000000s}};

    PostMatchResult Rank(MMRRequest request, int mmr, int matches) {
        auto scope = TrackerScope(request.playlist);
        return {std::move(request), mmr, matches, {}, std::move(scope)};
    }

    struct Gate {
        std::promise<void> entered;
        std::promise<void> release;
        std::shared_future<void> open = release.get_future().share();
    };

    int InstallGate(DatabaseManager& db, Gate& gate, const char* trigger) {
        const int rc = sqlite3_create_function_v2(db.GetRawDb(), "hold_insert", 0, SQLITE_UTF8, &gate, [](sqlite3_context* ctx, int, sqlite3_value**) {
                                                      auto& gate = *static_cast<Gate*>(sqlite3_user_data(ctx));
                                                      gate.entered.set_value();
                                                      if (gate.open.wait_for(2s) != std::future_status::ready)
                                                          sqlite3_result_error(ctx, "test gate timed out", -1); }, nullptr, nullptr, nullptr);
        return rc == SQLITE_OK ? sqlite3_exec(db.GetRawDb(), trigger, nullptr, nullptr, nullptr) : rc;
    }

    class SessionCoreOrdering : public ::testing::Test {
      protected:
        void SetUp() override {
            ASSERT_TRUE(db->Initialize(":memory:"));
            LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
                match.myPrimaryId = kLocalId;
                match.roster[kLocalId] = PlayerData{.primaryId = kLocalId,
                                                    .name = "Hero",
                                                    .team = 0,
                                                    .mmr = 1200,
                                                    .rankVerificationSource = "Tracker",
                                                    .rankReceivedAtMs = 1699999999000,
                                                    .playlists = {{"1v1", 1200}},
                                                    .playlistMatches = {{"1v1", 50}},
                                                    .rankCounterBuckets = {{"1v1", 10}}};
            });
        }

        SideEffects Process(SessionMessage::Payload message) {
            return core.Process({std::move(message), kStamp});
        }

        void Route(SideEffects effects) {
            ranks.Observe(effects);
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
            return ranks.Reply(kGuid, 1209, 51);
        }
        SideEffects ReplyStale(MMRRequest& request) {
            auto result = Process(Rank(request, 1200, 50));
            if (result.retryPostMatch) {
                request = result.retryPostMatch->request;
                --request.retriesRemaining;
            }
            return result;
        }
        bool FetchesOpeningRating() {
            return !core.PrepareEffects(SideEffects{.fetchMmrQueue = {{kLocalId, "Hero"}}}).fetchMmrQueue.empty();
        }

        void ExpectSavedRating(int rating) {
            db->StopAndDrain();
            sqlite3_stmt* stmt = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(db->GetRawDb(), R"(
                SELECT r.post_mmr, r.post_state FROM MatchPlayers p JOIN Matches m ON m.id = p.match_id
                JOIN MatchRatingAttributions r ON r.player_row_id = p.id
                WHERE p.primary_id = ? AND m.match_guid = ? AND m.result_pending = 0
            )",
                                         -1, &stmt, nullptr),
                      SQLITE_OK);
            const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(stmt, sqlite3_finalize);
            sqlite3_bind_text(stmt, 1, kLocalId, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 2, kGuid, -1, SQLITE_STATIC);
            ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
            EXPECT_EQ(sqlite3_column_int(stmt, 0), rating);
            EXPECT_EQ(sqlite3_column_int(stmt, 1), 2);
            EXPECT_EQ(sqlite3_step(stmt), SQLITE_DONE);
        }

        std::shared_ptr<SessionState> state = std::make_shared<SessionState>();
        std::shared_ptr<DatabaseManager> db = std::make_shared<DatabaseManager>();
        std::shared_ptr<MmrService> mmr = std::make_shared<MmrService>(state->liveMatch);
        SessionCore core{*state};
        ScriptedRanks ranks{core, *state};
    };
}

TEST_F(SessionCoreOrdering, UntimedServerRosterAndPostPersistTheObservedLoss) {
    const auto rank = [](int rating, int count) {
        return NormalizedProfileResult{.bestMmr = rating, .playlistMMRs = {{"1v1", rating}}, .playlistMatches = {{"1v1", count}}, .rankVerificationSource = "ServerA", .counterBuckets = {{"1v1", 10}}};
    };
    Process(ProfileResult{{.primaryId = kLocalId}, rank(1179, 106)});
    StartMatch();
    auto ended = Process(TelemetryEvents::MatchEndedEvent{.matchGuid = kGuid, .winnerTeam = 1});
    ASSERT_TRUE(ended.fetchPostMatch);
    const auto request = *ended.fetchPostMatch;
    EXPECT_EQ(request.previousMmr, 1179);
    EXPECT_EQ(request.previousMatches, 106);
    ASSERT_TRUE(ended.saveSnapshot.localRating);
    EXPECT_TRUE(ended.saveSnapshot.localRating->counterOriginJson);
    Route(std::move(ended));

    auto confirmed = core.Process({PostMatchResult{request, 1170, 107, rank(1170, 107), {"ServerA", 10}},
                                   {kStamp.steady + 3s, kStamp.wall + 3s}});
    EXPECT_FALSE(confirmed.retryPostMatch);
    ASSERT_EQ(confirmed.ratingSpans.size(), 1u);
    ASSERT_EQ(confirmed.ratingSpans.front().size(), 1u);
    const auto& facts = confirmed.ratingSpans.front().front().attribution;
    EXPECT_EQ(facts.pre.mmr, 1179);
    EXPECT_EQ(facts.post.mmr, 1170);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->sessionTotals.mmrChangeByPlaylist.at("1v1"), -9);
    Route(std::move(confirmed));
    ExpectSavedRating(1170);
}

TEST_F(SessionCoreOrdering, OrdinaryRankResultArrivesBeforeInsertCompletes) {
    Gate gate;
    ASSERT_EQ(InstallGate(*db, gate, "CREATE TEMP TRIGGER block_match_insert BEFORE INSERT ON Matches BEGIN SELECT hold_insert(); END;"),
              SQLITE_OK);
    StartMatch();
    Route(End());
    EXPECT_EQ(gate.entered.get_future().wait_for(2s), std::future_status::ready);
    Route(ranks.Reply(kGuid, 1209, 51));
    gate.release.set_value();
    ExpectSavedRating(1209);
}

TEST_F(SessionCoreOrdering, UnmatchedRankResultCannotFinalizeLiveMatch) {
    StartMatch();
    MMRRequest request{.primaryId = kLocalId, .reason = MMRRequestReason::PostMatch, .matchGuid = kGuid, .playlist = "1v1"};
    auto early = Process(Rank(request, 1209, 51));
    EXPECT_FALSE(early.saveMatch);
    EXPECT_TRUE(early.ratingSpans.empty());
    Route(std::move(early));
    EXPECT_FALSE(state->liveMatch->GetSnapshot()->matchFinalized);
    auto destroyed = Destroy();
    EXPECT_TRUE(destroyed.pendingDestroyedMatch);
    EXPECT_TRUE(destroyed.provisionalSaveSnapshot);
    Route(std::move(destroyed));
    Route(Confirm());
    ExpectSavedRating(1209);
}

TEST_F(SessionCoreOrdering, ConfirmationSavesCaptureBeforeRatingAndSuppressesLateMatchEnded) {
    StartMatch();
    auto destroyed = Destroy();
    ASSERT_TRUE(destroyed.pendingDestroyedMatch);
    EXPECT_TRUE(destroyed.provisionalSaveSnapshot);
    Route(std::move(destroyed));
    auto confirmation = Confirm();
    ASSERT_TRUE(confirmation.saveMatch);
    EXPECT_EQ(confirmation.saveSnapshot.matchGuid, kGuid);
    ASSERT_EQ(confirmation.ratingSpans.size(), 1u);
    ASSERT_EQ(confirmation.ratingSpans.front().size(), 1u);
    EXPECT_EQ(confirmation.ratingSpans.front().front().attribution.post.mmr, 1209);
    EXPECT_EQ(confirmation.ratingSpans.front().front().confirmedWin, true);
    Route(std::move(confirmation));
    EXPECT_FALSE(End().saveMatch);
    ExpectSavedRating(1209);
}

TEST_F(SessionCoreOrdering, MatchEndedSavesCaptureBeforeConfirmationRating) {
    StartMatch();
    auto destroyed = Destroy();
    ASSERT_TRUE(destroyed.pendingDestroyedMatch);
    EXPECT_TRUE(destroyed.provisionalSaveSnapshot);
    Route(std::move(destroyed));
    Route(End());
    auto confirmation = Confirm();
    EXPECT_FALSE(confirmation.saveMatch);
    ASSERT_EQ(confirmation.ratingSpans.size(), 1u);
    ASSERT_EQ(confirmation.ratingSpans.front().size(), 1u);
    EXPECT_EQ(confirmation.ratingSpans.front().front().attribution.post.mmr, 1209);
    EXPECT_FALSE(confirmation.ratingSpans.front().front().confirmedWin);
    Route(std::move(confirmation));
    ExpectSavedRating(1209);
}

TEST_F(SessionCoreOrdering, DuplicateRankResultDoesNotRepeatCorrections) {
    StartMatch();
    auto ended = End();
    ASSERT_TRUE(ended.fetchPostMatch);
    const auto result = Rank(*ended.fetchPostMatch, 1209, 51);
    Route(std::move(ended));
    auto confirmed = Process(result);
    ASSERT_EQ(confirmed.ratingSpans.size(), 1u);
    Route(std::move(confirmed));
    const auto duplicate = Process(result);
    EXPECT_TRUE(duplicate.ratingSpans.empty());
    EXPECT_FALSE(duplicate.updateSession);
    EXPECT_FALSE(duplicate.retryPostMatch);
    EXPECT_EQ(PlaylistMatchPoints(*state, "1v1").size(), 1u);
    ExpectSavedRating(1209);
}

TEST_F(SessionCoreOrdering, AccountSwitchPreservesHistoryCorrectionForOriginalAccount) {
    StartMatch();
    auto ended = End();
    ASSERT_TRUE(ended.fetchPostMatch);
    const auto result = Rank(*ended.fetchPostMatch, 1209, 51);
    Route(std::move(ended));
    Process(SelectIdentity{"Epic|alt"});
    Route(Process(result));
    EXPECT_EQ(state->liveMatch->GetSnapshot()->myPrimaryId, "Epic|alt");
    EXPECT_TRUE(PlaylistMatchPoints(*state, "1v1").empty());
    const auto graph = state->liveMatch->GetSnapshot()->sessionGraph;
    const auto* original = graph->FindAccount(kLocalId);
    ASSERT_NE(original, nullptr);
    ASSERT_NE(original->FindPlaylist("1v1"), nullptr);
    EXPECT_EQ(original->FindPlaylist("1v1")->raw.at(0).mmr, 1209);
    ExpectSavedRating(1209);
}

TEST_F(SessionCoreOrdering, AutoAndManualSwitchesRestoreSeparateRecordsGraphsAndArchives) {
    const auto original = Config::Read();
    auto restore = std::shared_ptr<void>(nullptr, [&](void*) { Config::Update([&](ConfigData& c) { c = original; }, false); });
    Config::Update([](ConfigData& c) {
        c.reset_session_on_close = true;
        c.enable_mmr_tracking = true;
    },
                   false);
    constexpr auto alt = "Epic|alt";
    StartMatch();
    Process(TelemetryEvents::UpdateStateEvent{
        .arena = "stadium_p", .matchGuid = kGuid, .playlistId = 10, .players = {{.primaryId = kLocalId, .name = "Hero", .team = 0, .goals = 3}}});
    Route(End());

    Process(TelemetryEvents::MatchCreatedEvent{"alt-match"});
    auto switched = Process(TelemetryEvents::UpdateStateEvent{
        .arena = "stadium_p", .matchGuid = "alt-match", .playlistId = 10, .cameraTargetPlayerId = alt, .players = {{.primaryId = alt, .team = 0, .goals = 1}}});
    EXPECT_EQ(switched.persistLocalPrimaryId, alt);
    ASSERT_EQ(state->liveMatch->GetSnapshot()->myPrimaryId, alt);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->sessionTotals.wins, 0);
    Process(ProfileResult{MMRRequest{.primaryId = alt},
                          NormalizedProfileResult{.playlistMMRs = {{"1v1", 1500}},
                                                  .playlistMatches = {{"1v1", 30}},
                                                  .counterBuckets = {{"1v1", 10}}}});
    Process(TelemetryEvents::RoundStartedEvent{"alt-match"});
    auto loss = Process(TelemetryEvents::MatchEndedEvent{.matchGuid = "alt-match", .winnerTeam = 1});
    ASSERT_TRUE(loss.fetchPostMatch);
    EXPECT_EQ(loss.fetchPostMatch->previousMmr, 1500);
    Route(std::move(loss));
    Route(ranks.Reply("alt-match", 1491, 31));
    Route(Confirm());

    const auto other = state->liveMatch->GetSnapshot();
    EXPECT_EQ(other->sessionTotals.wins, 0);
    EXPECT_EQ(other->sessionTotals.losses, 1);
    EXPECT_EQ(other->sessionTotals.goals, 1);
    EXPECT_EQ(other->sessionTotals.totalMmrChange, -9);
    EXPECT_EQ(other->sessionMatchGuids, std::vector<std::string>{"alt-match"});
    ASSERT_TRUE(other->finalizedSessionMatches);
    ASSERT_EQ(other->finalizedSessionMatches->size(), 1u);
    EXPECT_EQ(other->finalizedSessionMatches->front().account, alt);

    Process(SelectIdentity{kLocalId});
    const auto first = state->liveMatch->GetSnapshot();
    EXPECT_EQ(first->sessionTotals.wins, 1);
    EXPECT_EQ(first->sessionTotals.losses, 0);
    EXPECT_EQ(first->sessionTotals.goals, 3);
    EXPECT_EQ(first->sessionTotals.totalMmrChange, 9);
    EXPECT_EQ(first->sessionMatchGuids, std::vector<std::string>{kGuid});
    EXPECT_EQ(first->sessionGamemodes.at("1v1").wins, 1);
    EXPECT_EQ(first->sessionGamemodes.at("1v1").losses, 0);

    Route(Process(TelemetryDisconnected{false}));
    Process(SelectIdentity{alt});
    const auto recap = state->liveMatch->GetSnapshot()->lastSessionRecap;
    ASSERT_TRUE(recap.valid);
    EXPECT_EQ(recap.account, alt);
    EXPECT_EQ(recap.totals.goals, 1);
    db->StopAndDrain();
    const auto a = db->ListSessions(kLocalId);
    const auto b = db->ListSessions(alt);
    ASSERT_EQ(a.size(), 1u);
    ASSERT_EQ(b.size(), 1u);
    EXPECT_NE(a.front().ratingGeneration, b.front().ratingGeneration);
    EXPECT_EQ(a.front().Games(), 1);
    EXPECT_EQ(a.front().totals.goals, 3);
    EXPECT_EQ(a.front().NetMmrChange(), 9);
    EXPECT_EQ(b.front().Games(), 1);
    EXPECT_EQ(b.front().totals.goals, 1);
    EXPECT_EQ(b.front().NetMmrChange(), -9);
}

TEST_F(SessionCoreOrdering, LateDestroyedResultUpdatesOnlyTheInactiveAccountAfterClose) {
    const auto original = Config::Read();
    auto restore = std::shared_ptr<void>(nullptr, [&](void*) { Config::Update([&](ConfigData& c) { c = original; }, false); });
    Config::Update([](ConfigData& c) { c.reset_session_on_close = true; }, false);
    StartMatch();
    Route(Destroy());
    Process(SelectIdentity{"Epic|alt"});
    Route(Process(TelemetryDisconnected{false}));
    Route(Confirm());
    auto active = state->liveMatch->GetSnapshot();
    EXPECT_FALSE(active->lastSessionRecap.valid);
    EXPECT_EQ(active->sessionTotals.wins, 0);
    EXPECT_EQ(active->sessionTotals.losses, 0);
    Process(SelectIdentity{kLocalId});
    const auto first = state->liveMatch->GetSnapshot();
    EXPECT_EQ(first->sessionTotals.wins, 0);
    ASSERT_TRUE(first->lastSessionRecap.valid);
    EXPECT_EQ(first->lastSessionRecap.totals.wins, 1);
    EXPECT_EQ(first->lastSessionRecap.NetMmrChange(), 9);
    db->StopAndDrain();
    EXPECT_TRUE(db->ListSessions("Epic|alt").empty());
    const auto archived = db->ListSessions(kLocalId);
    ASSERT_EQ(archived.size(), 1u);
    EXPECT_EQ(archived.front().totals.wins, 1);
    EXPECT_EQ(archived.front().NetMmrChange(), 9);
}

TEST_F(SessionCoreOrdering, TrailingExitCountsOnceWhileTheRatingArrivesInTheNextMatch) {
    StartMatch();
    auto exit = Process(TelemetryEvents::MatchDestroyedEvent{.matchGuid = kGuid, .teamScores = {1, 4}, .hasTeamScores = true});
    ASSERT_TRUE(exit.saveMatch);
    ASSERT_TRUE(exit.fetchPostMatch);
    EXPECT_FALSE(exit.saveSnapshot.resultPending);
    EXPECT_EQ(exit.saveSnapshot.winnerTeam, 1);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->sessionTotals.losses, 1);
    Route(std::move(exit));

    Route(Process(TelemetryEvents::MatchCreatedEvent{"next"}));
    auto rating = ranks.Reply(kGuid, 1191, 51);
    EXPECT_FALSE(rating.saveMatch);
    Route(std::move(rating));
    const auto live = state->liveMatch->GetSnapshot();
    EXPECT_EQ(live->matchGuid, "next");
    EXPECT_FALSE(live->matchFinalized);
    EXPECT_EQ(live->sessionTotals.losses, 1);
    EXPECT_EQ(live->sessionTotals.wins, 0);
    ExpectSavedRating(1191);
}

TEST_F(SessionCoreOrdering, ChosenResultCountsOnceAndLaterRatingOnlyAddsTheMmr) {
    StartMatch();
    Route(Destroy());
    db->StopAndDrain();
    auto chosen = Process(MatchResultChosen{kGuid, true});
    ASSERT_TRUE(chosen.saveMatch);
    EXPECT_EQ(chosen.saveSnapshot.winnerTeam, 0);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->sessionTotals.wins, 1);
    EXPECT_FALSE(Process(MatchResultChosen{kGuid, true}).saveMatch);

    const auto rated = Confirm();
    EXPECT_FALSE(rated.saveMatch);
    ASSERT_EQ(rated.ratingSpans.size(), 1u);
    EXPECT_EQ(rated.ratingSpans.front().front().attribution.post.mmr, 1209);
    EXPECT_FALSE(rated.ratingSpans.front().front().confirmedWin);
    const auto live = state->liveMatch->GetSnapshot();
    EXPECT_EQ(live->sessionTotals.wins, 1);
    EXPECT_EQ(live->sessionTotals.losses, 0);
    EXPECT_EQ(live->sessionTotals.totalMmrChange, 9);
}

TEST_F(SessionCoreOrdering, PendingEndWhileViewingAnotherAccountDoesNotCountAgainstIt) {
    StartMatch();
    Route(Destroy());
    Process(SelectIdentity{"Epic|alt"});
    Route(End());
    const auto active = state->liveMatch->GetSnapshot();
    EXPECT_EQ(active->sessionTotals.wins, 0);
    EXPECT_FALSE(active->finalizedSessionMatches);
    EXPECT_TRUE(active->sessionMatchGuids.empty());
    Process(SelectIdentity{kLocalId});
    const auto first = state->liveMatch->GetSnapshot();
    EXPECT_EQ(first->sessionTotals.wins, 1);
    EXPECT_EQ(first->sessionMatchGuids, std::vector<std::string>{kGuid});
}

TEST_F(SessionCoreOrdering, DeletionDiscardsRecapsAndRejectsLateResultsEvenAfterReselection) {
    Process(ProfileResult{MMRRequest{.primaryId = kLocalId},
                          NormalizedProfileResult{.playlistMMRs = {{"1v1", 1200}},
                                                  .playlistMatches = {{"1v1", 50}},
                                                  .counterBuckets = {{"1v1", 10}}}});
    StartMatch();
    Route(Destroy());
    const auto before = state->liveMatch->GetSnapshot();
    ASSERT_FALSE(before->sessionGraph->accounts.empty());
    Process(SelectIdentity{"Epic|alt"});
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.lastSessionRecap.valid = true;
        match.lastSessionRecap.totals.wins = 4;
        match.sessionTotals.losses = 2;
    });
    auto deletion = Process(ClearLocalIdentity{});
    EXPECT_TRUE(deletion.clearKnownPrimaryIds);
    EXPECT_FALSE(deletion.persistSession);
    EXPECT_TRUE(deletion.additionalSessionSaves.empty());
    const auto cleared = state->liveMatch->GetSnapshot();
    EXPECT_GT(cleared->sessionGeneration, before->sessionGeneration);
    EXPECT_TRUE(cleared->myPrimaryId.empty());
    EXPECT_TRUE(cleared->sessionGraph->mmrOwnerPrimaryId.empty());
    EXPECT_TRUE(cleared->sessionGraph->accounts.empty());
    EXPECT_EQ(cleared->sessionTotals.losses, 0);
    EXPECT_FALSE(cleared->lastSessionRecap.valid);

    Process(SelectIdentity{kLocalId});
    const auto late = Confirm();
    EXPECT_FALSE(late.saveMatch);
    EXPECT_TRUE(late.ratingSpans.empty());
    EXPECT_FALSE(late.updateSession);
    EXPECT_FALSE(End().saveMatch);
    Process(ProfileResult{MMRRequest{.primaryId = kLocalId, .sessionGeneration = before->sessionGeneration},
                          NormalizedProfileResult{.playlistMMRs = {{"1v1", 1209}}}});
    const auto after = state->liveMatch->GetSnapshot();
    EXPECT_TRUE(after->roster.empty());
    EXPECT_TRUE(after->sessionGraph->accounts.empty());
    EXPECT_FALSE(after->lastSessionRecap.valid);
    EXPECT_EQ(after->sessionTotals.wins, 0);
    auto close = Process(TelemetryDisconnected{false});
    EXPECT_FALSE(close.persistSession);
    EXPECT_TRUE(close.additionalSessionSaves.empty());
}

TEST_F(SessionCoreOrdering, PreviousGenerationRatingFollowsRecapInsertOnWriter) {
    const auto originalConfig = Config::Read();
    auto restore = std::shared_ptr<void>(nullptr, [&](void*) { Config::Update([&](ConfigData& c) { c = originalConfig; }, false); });
    Config::Update([](ConfigData& c) { c.reset_session_on_close = true; }, false);
    MMRRequest roster{.primaryId = kLocalId};
    NormalizedProfileResult profile;
    profile.playlistMMRs["1v1"] = 1200;
    profile.playlistMatches["1v1"] = 50;
    profile.counterBuckets["1v1"] = 10;
    Route(Process(ProfileResult{std::move(roster), std::move(profile)}));
    StartMatch();
    auto ended = End();
    ASSERT_TRUE(ended.fetchPostMatch);
    auto result = Rank(*ended.fetchPostMatch, 1209, 51);
    Route(std::move(ended));

    Gate gate;
    // Install the trigger after the match insert, before the session is persisted.
    ASSERT_EQ(InstallGate(*db, gate, "CREATE TEMP TRIGGER block_recap_insert BEFORE INSERT ON Sessions BEGIN SELECT hold_insert(); END;"),
              SQLITE_OK);
    auto disconnect = Process(TelemetryDisconnected{false});
    ASSERT_TRUE(disconnect.persistSession);
    EXPECT_EQ(disconnect.persistSession->NetMmrChange(), 0);
    Route(std::move(disconnect));
    EXPECT_EQ(gate.entered.get_future().wait_for(2s), std::future_status::ready);
    result.request.dispatchSessionGeneration = state->liveMatch->GetSnapshot()->sessionGeneration;
    auto corrected = Process(std::move(result));
    EXPECT_TRUE(corrected.updateSession);
    EXPECT_TRUE(state->liveMatch->GetSnapshot()->matchGuid.empty());
    EXPECT_EQ(state->liveMatch->GetSnapshot()->sessionTotals.wins, 0);
    EXPECT_TRUE(PlaylistMatchPoints(*state, "1v1").empty());
    Route(std::move(corrected));
    gate.release.set_value();
    ExpectSavedRating(1209);
    const auto sessions = db->ListSessions(kLocalId, 0, 10);
    ASSERT_EQ(sessions.size(), 1u);
    EXPECT_EQ(sessions.front().NetMmrChange(), 9);
}

TEST_F(SessionCoreOrdering, PostMatchProfileUsesDispatchSessionAfterReset) {
    const auto originalConfig = Config::Read();
    auto restore = std::shared_ptr<void>(nullptr, [&](void*) { Config::Update([&](ConfigData& c) { c = originalConfig; }, false); });
    Config::Update([](ConfigData& c) { c.reset_session_on_close = true; }, false);
    StartMatch();
    auto ended = End();
    ASSERT_TRUE(ended.fetchPostMatch);
    auto result = Rank(*ended.fetchPostMatch, 1209, 51);
    Route(std::move(ended));
    Route(Process(TelemetryDisconnected{false}));

    const auto current = state->liveMatch->GetSnapshot()->sessionGeneration;
    ASSERT_GT(current, result.request.sessionGeneration);
    result.request.dispatchSessionGeneration = current;
    result.profile = NormalizedProfileResult{.playlistMMRs = {{"1v1", 1209}, {"2v2", 1350}},
                                             .playlistMatches = {{"1v1", 51}, {"2v2", 52}}};
    auto corrected = Process(std::move(result));
    ASSERT_EQ(corrected.ratingSpans.size(), 1u);
    Route(std::move(corrected));
    const auto live = state->liveMatch->GetSnapshot();
    ASSERT_TRUE(live->roster.contains(kLocalId));
    EXPECT_EQ(live->roster.at(kLocalId).playlists.at("2v2"), 1350);
    const auto* other = live->sessionGraph->FindPlaylist("2v2");
    ASSERT_NE(other, nullptr);
    ASSERT_EQ(other->raw.size(), 1u);
    EXPECT_EQ(other->raw.front().mmr, 1350);
    EXPECT_TRUE(PlaylistMatchPoints(*state, "1v1").empty());
    EXPECT_TRUE(core.PrepareEffects(SideEffects{.fetchMmrQueue = {{kLocalId, "Hero"}}}).fetchMmrQueue.empty());
    ExpectSavedRating(1209);
}

TEST_F(SessionCoreOrdering, CoveredRequestPublishesItsOutstandingProfileOnlyOnce) {
    StartMatch();
    auto ended = End();
    ASSERT_TRUE(ended.fetchPostMatch);
    auto request = *ended.fetchPostMatch;
    Route(std::move(ended));
    auto stale = Process(Rank(request, 1200, 50));
    ASSERT_TRUE(stale.retryPostMatch);
    request = std::move(stale.retryPostMatch->request);
    --request.retriesRemaining;

    SideEffects next;
    next.saveMatch = true;
    next.saveSnapshot.ratingCapture = MatchRatingCapture{"later-generation", 1};
    next.postMatchMmrRefresh = PostMatchMmrRefresh{kLocalId, "Hero", "later", "1v1", 1200, 50, true, true};
    SeedTrackerBoundary(*next.postMatchMmrRefresh);
    next = core.PrepareEffects(std::move(next));
    ASSERT_TRUE(next.fetchPostMatch);
    const auto coverage = Process(Rank(*next.fetchPostMatch, 1218, 52));
    ASSERT_EQ(coverage.ratingSpans.size(), 1u);
    ASSERT_EQ(coverage.ratingSpans.front().size(), 2u);

    request.dispatchSessionGeneration = state->liveMatch->GetSnapshot()->sessionGeneration;
    auto late = Rank(std::move(request), 1218, 52);
    late.profile = NormalizedProfileResult{.playlistMMRs = {{"1v1", 1218}, {"2v2", 1380}},
                                           .playlistMatches = {{"1v1", 52}, {"2v2", 40}}};
    EXPECT_TRUE(Process(late).ratingSpans.empty());
    const auto published = state->liveMatch->GetSnapshot();
    EXPECT_EQ(published->roster.at(kLocalId).playlists.at("2v2"), 1380);
    EXPECT_TRUE(core.PrepareEffects(SideEffects{.fetchMmrQueue = {{kLocalId, "Hero"}}}).fetchMmrQueue.empty());
    late.profile->playlistMMRs["2v2"] = 1400;
    EXPECT_TRUE(Process(std::move(late)).ratingSpans.empty());
    EXPECT_EQ(state->liveMatch->GetSnapshot()->roster.at(kLocalId).playlists.at("2v2"), 1380);
}

TEST_F(SessionCoreOrdering, ManualResetMidMatchArchivesEarlierGamesAndCountsTheCurrentOne) {
    constexpr auto opponent = "Epic|opponent";
    constexpr auto next = "after-reset";
    StartMatch();
    Route(End());
    Process(TelemetryEvents::MatchCreatedEvent{next});
    Process(TelemetryEvents::UpdateStateEvent{
        .arena = "stadium_p", .matchGuid = next, .playlistId = 10, .players = {{.primaryId = kLocalId, .name = "Hero", .team = 0}, {.primaryId = opponent, .name = "Opponent", .team = 1}}});
    Process(TelemetryEvents::RoundStartedEvent{next});
    const auto before = state->liveMatch->GetSnapshot();
    ASSERT_EQ(before->sessionTotals.wins, 1);
    ASSERT_FALSE(before->roster.at(opponent).fetched);

    Route(Process(ResetSession{}));
    const auto reset = state->liveMatch->GetSnapshot();
    EXPECT_TRUE(reset->inMatch);
    EXPECT_EQ(reset->matchGuid, next);
    EXPECT_EQ(reset->sessionTotals.wins, 0);
    EXPECT_EQ(reset->recapSequence, before->recapSequence);
    ASSERT_TRUE(reset->lastSessionRecap.valid);

    Process(ProfileResult{MMRRequest{.primaryId = opponent,
                                     .sessionGeneration = before->sessionGeneration,
                                     .matchGeneration = before->activeMatchGeneration,
                                     .localAccount = kLocalId},
                          NormalizedProfileResult{.bestMmr = 1300, .playlistMMRs = {{"1v1", 1300}}}});
    EXPECT_TRUE(state->liveMatch->GetSnapshot()->roster.at(opponent).fetched);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->roster.at(opponent).mmr, 1300);

    Route(Confirm());
    Route(Process(TelemetryEvents::MatchEndedEvent{.matchGuid = next, .winnerTeam = 1}));
    Route(Process(ResetSession{}));
    // Nothing has been played since, so another reset must not replace the recap.
    EXPECT_FALSE(Process(ResetSession{}).persistSession);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->lastSessionRecap.matchGuids, std::vector<std::string>{next});

    db->StopAndDrain();
    const auto sessions = db->ListSessions(kLocalId);
    ASSERT_EQ(sessions.size(), 2u);
    const auto warmup = std::ranges::find_if(sessions, [](const auto& s) { return s.totals.wins == 1; });
    ASSERT_NE(warmup, sessions.end());
    EXPECT_EQ(warmup->Games(), 1);
    EXPECT_EQ(warmup->NetMmrChange(), 9);
    const auto ranked = std::ranges::find_if(sessions, [](const auto& s) { return s.totals.losses == 1; });
    ASSERT_NE(ranked, sessions.end());
    EXPECT_EQ(ranked->Games(), 1);
}

TEST_F(SessionCoreOrdering, RosterFetchFailureRequiresCurrentMatchAndAccount) {
    StartMatch();
    const auto current = state->liveMatch->GetSnapshot();
    ASSERT_GT(current->activeMatchGeneration, 0u);
    constexpr auto player = "Epic|opponent";
    ASSERT_TRUE(current->roster.contains(player));
    const auto match = current->activeMatchGeneration;
    const auto checkStale = [&](RosterFetchFailed failure, const char* cause) {
        SCOPED_TRACE(cause);
        Process(std::move(failure));
        const auto snap = state->liveMatch->GetSnapshot();
        EXPECT_FALSE(snap->roster.at(player).fetched);
        EXPECT_FALSE(snap->roster.at(player).fetchFailed);
    };
    checkStale({player, match - 1, kLocalId}, "earlier match");
    checkStale({player, match, "Epic|another"}, "different account");

    Process(RosterFetchFailed{player, match, kLocalId});
    const auto snap = state->liveMatch->GetSnapshot();
    EXPECT_TRUE(snap->roster.at(player).fetched);
    EXPECT_TRUE(snap->roster.at(player).fetchFailed);
}

TEST_F(SessionCoreOrdering, RetryBudgetWaitsForConfirmationAndThenEstimates) {
    StartMatch();
    auto ended = End();
    ASSERT_TRUE(ended.fetchPostMatch);
    auto request = *ended.fetchPostMatch;
    Route(std::move(ended));
    const auto staleResult = Rank(request, 1200, 50);
    const auto stale = Process(staleResult);
    ASSERT_TRUE(stale.retryPostMatch);
    EXPECT_EQ(stale.retryPostMatch->delay, MmrTimings{}.stalePostMatchRetryDelay);
    EXPECT_TRUE(stale.ratingSpans.empty());
    EXPECT_TRUE(PlaylistMatchPoints(*state, "1v1").empty());
    EXPECT_FALSE(Process(staleResult).retryPostMatch);
    request = stale.retryPostMatch->request;
    --request.retriesRemaining;
    const auto fresh = Process(Rank(request, 1209, 51));
    ASSERT_EQ(fresh.ratingSpans.size(), 1u);
    EXPECT_EQ(fresh.ratingSpans.front().front().attribution.post.state, database::repository::RatingSideState::Observed);
    EXPECT_FALSE(fresh.retryPostMatch);

    SideEffects next;
    next.saveMatch = true;
    next.saveSnapshot.ratingCapture = MatchRatingCapture{"next-generation", 1};
    next.postMatchMmrRefresh = PostMatchMmrRefresh{kLocalId, "Hero", "next", "1v1", 1209, 51, true, true};
    SeedTrackerBoundary(*next.postMatchMmrRefresh);
    next = core.PrepareEffects(std::move(next));
    ASSERT_TRUE(next.fetchPostMatch);
    auto exhausted = *next.fetchPostMatch;
    do {
        auto result = Process(Rank(exhausted, 1209, 51));
        if (exhausted.retriesRemaining == 0) {
            ASSERT_EQ(result.ratingSpans.size(), 1u);
            EXPECT_EQ(result.ratingSpans.front().front().attribution.post.state, database::repository::RatingSideState::Estimated);
            EXPECT_FALSE(result.retryPostMatch);
            break;
        }
        ASSERT_TRUE(result.retryPostMatch);
        EXPECT_TRUE(result.ratingSpans.empty());
    } while (exhausted.retriesRemaining-- > 0);
}

TEST_F(SessionCoreOrdering, LeftMatchSettlesFromALaterPollAfterTheGameCloses) {
    StartMatch();
    auto left = Destroy();
    ASSERT_TRUE(left.fetchPostMatch);
    auto request = *left.fetchPostMatch;
    Route(std::move(left));
    while (request.retriesRemaining > 0) {
        const auto quick = ReplyStale(request);
        ASSERT_TRUE(quick.retryPostMatch);
        EXPECT_EQ(quick.retryPostMatch->delay, MmrTimings{}.stalePostMatchRetryDelay);
    }
    EXPECT_FALSE(FetchesOpeningRating());

    const auto followUp = ReplyStale(request);
    ASSERT_TRUE(followUp.retryPostMatch);
    EXPECT_EQ(followUp.retryPostMatch->delay, MmrTimings{}.leftMatchPollDelay);
    EXPECT_TRUE(FetchesOpeningRating());

    Route(Process(TelemetryDisconnected{false}));
    auto settled = Process(Rank(request, 1191, 51));
    ASSERT_EQ(settled.ratingSpans.size(), 1u);
    EXPECT_EQ(settled.ratingSpans.front().front().confirmedWin, false);
    EXPECT_FALSE(settled.retryPostMatch);
    Route(std::move(settled));
    ExpectSavedRating(1191);
}

TEST_F(SessionCoreOrdering, LeftMatchPollingStopsAfterItsBudget) {
    StartMatch();
    auto left = Destroy();
    ASSERT_TRUE(left.fetchPostMatch);
    auto request = *left.fetchPostMatch;
    while (request.retriesRemaining > 0)
        ASSERT_TRUE(ReplyStale(request).retryPostMatch);
    int polls = 0;
    while (ReplyStale(request).retryPostMatch)
        ASSERT_LT(++polls, 100);
    EXPECT_EQ(polls, 10);
}

TEST_F(SessionCoreOrdering, ChoosingAResultStopsLeftMatchPolling) {
    StartMatch();
    auto left = Destroy();
    ASSERT_TRUE(left.fetchPostMatch);
    auto request = *left.fetchPostMatch;
    while (request.retriesRemaining > 0)
        ASSERT_TRUE(ReplyStale(request).retryPostMatch);
    ASSERT_TRUE(ReplyStale(request).retryPostMatch);
    Process(MatchResultChosen{kGuid, false});
    EXPECT_FALSE(ReplyStale(request).retryPostMatch);
}

TEST_F(SessionCoreOrdering, RankResultAndNextMatchCreatedCanPostTogether) {
    StartMatch();
    auto ended = End();
    ASSERT_TRUE(ended.fetchPostMatch);
    const auto result = Rank(*ended.fetchPostMatch, 1209, 51);
    Route(std::move(ended));
    const auto old = state->liveMatch->GetSnapshot();

    SessionMailbox mailbox;
    std::latch go(2);
    {
        std::jthread rank([&] {
            go.arrive_and_wait();
            EXPECT_TRUE(mailbox.Post(result));
        });
        std::jthread telemetry([&] {
            go.arrive_and_wait();
            EXPECT_TRUE(mailbox.Post(TelemetryEvents::MatchCreatedEvent{"next-match"}));
        });
    }
    mailbox.Close();
    ranks.PumpEffects(mailbox, [&](SideEffects effects) { Route(std::move(effects)); });

    const auto live = state->liveMatch->GetSnapshot();
    EXPECT_EQ(live->matchGuid, "next-match");
    EXPECT_EQ(live->activeMatchGeneration, old->activeMatchGeneration + 1);
    EXPECT_EQ(live->summarySequence, old->summarySequence);
    EXPECT_FALSE(live->matchFinalized);
    const auto points = PlaylistMatchPoints(*state, "1v1");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points.front().matchGuid, kGuid);
    EXPECT_EQ(points.front().mmr, 1209);
    ExpectSavedRating(1209);
}

TEST_F(SessionCoreOrdering, TelemetryBurstUsesIdentitySelectedBeforeMatchEnd) {
    StartMatch();
    SessionMailbox mailbox;
    const auto postSample = [&](int score) {
        return mailbox.Post(TelemetryEvents::UpdateStateEvent{
            .arena = "stadium_p", .matchGuid = kGuid, .playlistId = 10, .teamScores = {score, 1}, .hasTeamScores = true, .teamScorePresent = {true, true}, .players = {{.primaryId = kLocalId, .name = "Hero", .team = 0}, {.primaryId = "Epic|opponent", .name = "Opponent", .team = 1}}});
    };
    for (int i = 0; i < 32; ++i)
        ASSERT_TRUE(postSample(2));
    ASSERT_TRUE(mailbox.Post(SelectIdentity{"Epic|opponent"}));
    for (int i = 0; i < 32; ++i)
        ASSERT_TRUE(postSample(3));
    ASSERT_TRUE(mailbox.Post(TelemetryEvents::MatchEndedEvent{.matchGuid = kGuid, .winnerTeam = 0}));
    ASSERT_TRUE(mailbox.Post(ClearLocalIdentity{}));
    mailbox.Close();

    std::optional<MatchSaveSnapshot> saved;
    ranks.PumpEffects(mailbox, [&](SideEffects effects) {
        if (effects.saveMatch) {
            ASSERT_FALSE(saved);
            saved = std::move(effects.saveSnapshot);
        }
    });
    ASSERT_TRUE(saved);
    EXPECT_EQ(saved->myPrimaryId, "Epic|opponent");
    EXPECT_EQ(saved->myTeam, 1);
    EXPECT_EQ(saved->winnerTeam, 0);
    EXPECT_EQ(saved->score[0], 3);
    EXPECT_TRUE(state->liveMatch->GetSnapshot()->myPrimaryId.empty());
}

TEST_F(SessionCoreOrdering, SimultaneousRankResultsKeepAccountsAndMatchesSeparate) {
    constexpr int accounts = 8;
    constexpr int matches = 12;
    SessionMailbox mailbox;
    std::latch start(accounts);
    std::vector<std::jthread> producers;
    for (int account = 0; account < accounts; ++account) {
        const std::string id = "Epic|rank-stress-" + std::to_string(account);
        std::vector<PostMatchResult> results;
        for (int match = 0; match < matches; ++match) {
            SideEffects pending;
            const int rating = 1200 + account * 100 + match * 9;
            const auto guid = id + "-" + std::to_string(match);
            pending.postMatchMmrRefresh = PostMatchMmrRefresh{id, "Player", guid, "1v1", rating, 50 + match, true, true};
            SeedTrackerBoundary(*pending.postMatchMmrRefresh);
            auto effects = core.PrepareEffects(std::move(pending));
            results.push_back(Rank(*effects.fetchPostMatch, rating + 9, 51 + match));
        }
        producers.emplace_back([&start, &mailbox, results = std::move(results)]() mutable {
            start.arrive_and_wait();
            for (auto& result : results)
                EXPECT_TRUE(mailbox.Post(std::move(result)));
        });
    }
    producers.clear();
    ranks.Drain(mailbox);
    const auto graph = state->liveMatch->GetSnapshot()->sessionGraph;
    for (int account = 0; account < accounts; ++account) {
        const std::string id = "Epic|rank-stress-" + std::to_string(account);
        const auto* owner = graph->FindAccount(id);
        ASSERT_NE(owner, nullptr);
        const auto* playlist = owner->FindPlaylist("1v1");
        ASSERT_NE(playlist, nullptr);
        ASSERT_EQ(playlist->raw.size(), matches);
        for (int match = 0; match < matches; ++match) {
            const auto& point = playlist->raw[match];
            EXPECT_EQ(point.matchGuid, id + "-" + std::to_string(match));
            EXPECT_EQ(point.mmr, 1200 + account * 100 + (match + 1) * 9);
            EXPECT_TRUE(point.trackerCovered);
        }
    }
    const auto metrics = mailbox.GetMetrics();
    RecordProperty("peak_depth", metrics.peakDepth);
    RecordProperty("peak_bytes", metrics.peakQueuedBytes);
    RecordProperty("peak_oldest_us", std::chrono::duration_cast<std::chrono::microseconds>(metrics.peakOldestAge).count());
}
