#include <gtest/gtest.h>
#include "../LiveMatchStoreTestAccess.hpp"
#include "../SessionTestState.hpp"
#include "network/mmr/MmrService.hpp"
#include "ScriptedRanks.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "core/state/SessionState.hpp"
#include "core/config/Config.hpp"
#include "core/reducer/TelemetryReducer.hpp"
#include "core/session/SessionCore.hpp"
#include "database/DatabaseManager.hpp"
#include "core/effects/EffectRouter.hpp"
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <utility>
#include <vector>

namespace {
    constexpr const char* kMe = "Steam|1001";
    constexpr const char* kAlt = "Epic|2002";
    const std::string kTracked = "Epic|0123456789abcdef0123456789abcdef";
    const std::string kOwner = kTracked + "|0";
    constexpr int64_t kRankBase = 1'800'000'000'000;

    SessionTimestamp AtMs(int64_t ms) {
        return {std::chrono::steady_clock::time_point{std::chrono::milliseconds{ms}},
                std::chrono::system_clock::time_point{std::chrono::milliseconds{kRankBase + ms}}};
    }

    NormalizedProfileResult ServerRank(int mmr, int matches, int64_t observed) {
        return {.bestMmr = mmr, .playlistMMRs = {{"2v2", mmr}}, .playlistMatches = {{"2v2", matches}}, .rankVerificationSource = "ServerA", .counterBuckets = {{"2v2", 11}}, .observedAtUnixMs = observed};
    }

    struct Rating {
        int mmr = 0;
        int matches = -1;
    };

    class SessionMmrLifecycleTest : public ::testing::Test {
      protected:
        void SetUp() override {
            originalConfig = Config::Read();
            Config::Update([](ConfigData& config) { config.enable_mmr_tracking = true; }, false);
            ResetCore();
        }

        void TearDown() override {
            Config::Update([this](ConfigData& config) { config = originalConfig; }, false);
        }

        void ResetCore() {
            ranks.reset();
            core.reset();
            state = std::make_shared<SessionState>();
            LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, kMe);
            core.emplace(*state);
            ranks.emplace(*core, *state);
        }

        void PublishRoster(const std::map<std::string, Rating>& playlists,
                           const std::string& primaryId = kMe,
                           std::optional<uint64_t> fetchedInSession = std::nullopt) {
            MMRRequest req;
            req.primaryId = primaryId;
            req.name = "Player";
            req.reason = MMRRequestReason::Roster;
            req.sessionGeneration = fetchedInSession.value_or(state->liveMatch->GetSnapshot()->sessionGeneration);
            NormalizedProfileResult profile;
            for (const auto& [playlist, rating] : playlists) {
                profile.playlistMMRs[playlist] = rating.mmr;
                profile.playlistMatches[playlist] = rating.matches;
                profile.counterBuckets[playlist] = TrackerScope(playlist).bucket;
                profile.bestMmr = (std::max)(profile.bestMmr, rating.mmr);
            }
            core->Process({ProfileResult{std::move(req), std::move(profile)}, SessionTimestamp::Now()});
        }

        void EnqueueMatch(const std::string& guid, const std::string& playlist, bool won,
                          Rating pre, const std::string& primaryId = kMe) {
            SideEffects effects;
            effects.postMatchMmrRefresh = PostMatchMmrRefresh{primaryId, "Player", guid, playlist, pre.mmr, pre.matches, pre.mmr > 0, won};
            SeedTrackerBoundary(*effects.postMatchMmrRefresh);
            ranks->Prepare(std::move(effects));
        }

        void PlayMatch(const std::string& guid, const std::string& playlist, bool won,
                       Rating pre, Rating post, const std::string& primaryId = kMe) {
            EnqueueMatch(guid, playlist, won, pre, primaryId);
            ranks->Reply(guid, post.mmr, post.matches);
        }

        SideEffects TrackedRank(NormalizedProfileResult profile, int64_t arrival, const std::string& account = kTracked) {
            MMRRequest request{.primaryId = account, .reason = MMRRequestReason::TrackedAccount};
            return core->Process({ProfileResult{std::move(request), std::move(profile)}, AtMs(arrival)});
        }

        SideEffects EndServerGame(const char* guid, bool won, int order, const std::string& account = kMe) {
            SideEffects effects;
            effects.saveMatch = true;
            effects.saveSnapshot.ratingCapture = MatchRatingCapture{"session", order};
            effects.postMatchMmrRefresh = PostMatchMmrRefresh{
                .primaryId = account, .matchGuid = guid, .playlist = "2v2", .previousMmr = 1200, .previousMatches = 50, .previousMmrIsPlaylistSpecific = true, .won = won, .counterScope = {"ServerA", 11}, .previousRankAtMs = kRankBase, .endedAtUnixMs = kRankBase + order * 1000};
            return core->PrepareEffects(std::move(effects));
        }

        void StartNewSession() {
            LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.StartNewSession(1700000000); });
        }
        void SwitchAccount(const std::string& primaryId) {
            core->Process({SelectIdentity{primaryId}, SessionTimestamp::Now()});
        }

        std::optional<int> SessionChange(const std::string& playlist) {
            const auto& changes = state->liveMatch->GetSnapshot()->sessionTotals.mmrChangeByPlaylist;
            const auto it = changes.find(playlist);
            if (it == changes.end()) return std::nullopt;
            return it->second;
        }

        int TotalChange() {
            return static_cast<int>(state->liveMatch->GetSnapshot()->sessionTotals.totalMmrChange);
        }

        std::vector<float> Graph(const std::string& playlist) {
            const auto graph = state->liveMatch->GetSnapshot()->sessionGraph;
            return RawGraphValues(graph->FindPlaylist(playlist));
        }

        std::optional<int> Baseline(const std::string& playlist) {
            const auto graph = state->liveMatch->GetSnapshot()->sessionGraph;
            const auto* series = graph->FindPlaylist(playlist);
            return series && series->opening ? std::optional{series->opening->mmr} : std::nullopt;
        }

        void RecordCountedGames(int wins) {
            LiveMatchStoreTestAccess::Update(*state->liveMatch, [wins](MatchState& ms) {
                ms.sessionTotals.wins += wins;
            });
        }

        std::optional<int> RecapChange(const std::string& playlist) {
            const auto& changes = state->liveMatch->GetSnapshot()->lastSessionRecap.totals.mmrChangeByPlaylist;
            const auto it = changes.find(playlist);
            if (it == changes.end()) return std::nullopt;
            return it->second;
        }

        int RecapTotal() {
            return static_cast<int>(state->liveMatch->GetSnapshot()->lastSessionRecap.totals.totalMmrChange);
        }

        std::shared_ptr<SessionState> state;
        std::optional<SessionCore> core;
        std::optional<ScriptedRanks> ranks;
        ConfigData originalConfig;
    };
} // namespace

TEST_F(SessionMmrLifecycleTest, SavedTrackedCountCoversSixRestoredGamesWithoutInventingIntermediateObservations) {
    using namespace database::repository;
    const bool won[] = {true, true, false, true, true, false};
    std::vector<RestorableRatingMatch> pending;
    for (int i = 0; i < 6; ++i) {
        MatchRatingAttribution facts{.ratingKey = "2v2", .segment = "old:1", .ordinal = i + 3, .coverage = RatingCoverage::Open};
        if (i == 0) {
            facts.pre = {.state = RatingSideState::Observed, .mmr = 1150, .evidence = RatingEvidence{.source = "ServerA", .receivedAtMs = kRankBase, .count = 109, .scope = "11", .effectiveFromMs = kRankBase - 100, .effectiveToMs = kRankBase - 100}};
        }
        if (i != 3) facts.post = {.state = RatingSideState::Estimated, .mmr = 1150 + (i + 1) * 9};
        pending.push_back({{{"old", i + 3}, "game" + std::to_string(i), kOwner, std::move(facts)},
                           "Player",
                           kRankBase + 1000 * (i + 1),
                           won[i]});
    }
    core->ResumeRatingWork(std::move(pending));
    auto profile = ServerRank(1170, 115, 0);
    profile.receivedAtMs = kRankBase + 7'000;
    const ReducerContext context{.nowUnixMs = kRankBase + 60'000};
    const auto effects = core->ApplyTrackedRank(kTracked, profile, context);
    ASSERT_EQ(effects.ratingSpans.size(), 1u);
    const auto& span = effects.ratingSpans.front();
    ASSERT_EQ(span.size(), 6u);
    EXPECT_EQ(span.front().attribution.pre.mmr, 1150);
    EXPECT_EQ(span.front().attribution.pre.state, RatingSideState::Observed);
    for (size_t i = 0; i < span.size(); ++i) {
        SCOPED_TRACE(i);
        const auto& write = span[i];
        EXPECT_EQ(write.account, kOwner);
        EXPECT_EQ(write.matchGuid, "game" + std::to_string(i));
        EXPECT_TRUE(write.restored);
        EXPECT_EQ(write.outcome, won[i]);
        EXPECT_EQ(write.attribution.coverage, RatingCoverage::Covered);
        ASSERT_TRUE(write.attribution.pre.mmr);
        ASSERT_TRUE(write.attribution.post.mmr);
        EXPECT_EQ(*write.attribution.post.mmr > *write.attribution.pre.mmr, won[i]);
        if (i + 1 == span.size()) break;
        EXPECT_EQ(write.attribution.post.state, RatingSideState::Estimated);
        EXPECT_FALSE(write.attribution.post.evidence);
        EXPECT_EQ(write.attribution.post, span[i + 1].attribution.pre);
    }
    const auto& last = span.back().attribution.post;
    EXPECT_EQ(last.state, RatingSideState::Observed);
    EXPECT_EQ(last.mmr, 1170);
    ASSERT_TRUE(last.evidence);
    EXPECT_EQ(last.evidence->count, 115);
    EXPECT_EQ(last.evidence->receivedAtMs, profile.receivedAtMs);
    EXPECT_TRUE(core->ApplyTrackedRank(kTracked, profile, context).ratingSpans.empty());
    EXPECT_TRUE(Graph("2v2").empty());
    EXPECT_TRUE(state->liveMatch->GetSnapshot()->roster.empty());
}

TEST_F(SessionMmrLifecycleTest, TrackedRefreshNeedsTheExactOwnerCounterAndAnEndedGame) {
    EndServerGame("win", true, 1, kOwner);
    EndServerGame("split", true, 1, kTracked + "|1");
    EndServerGame("other-platform", true, 1, "Switch|0123456789abcdef0123456789abcdef|0");
    const auto current = ServerRank(1210, 51, kRankBase + 4'000);
    EXPECT_TRUE(TrackedRank(current, 5'000, "Epic|0123456789abcdef0123456789abcdeff").ratingSpans.empty());
    auto missing = current;
    missing.counterBuckets.clear();
    EXPECT_TRUE(TrackedRank(missing, 5'000).ratingSpans.empty());
    missing = current;
    missing.playlistMatches.clear();
    EXPECT_TRUE(TrackedRank(missing, 5'000).ratingSpans.empty());
    missing = current;
    missing.playlistMMRs = {{"3v3", 1210}, {"best", 1210}};
    EXPECT_TRUE(TrackedRank(missing, 5'000).ratingSpans.empty());
    auto wrong = current;
    wrong.rankVerificationSource = "Tracker";
    EXPECT_TRUE(TrackedRank(wrong, 5'000).ratingSpans.empty());
    wrong = current;
    wrong.counterBuckets.at("2v2") = 13;
    EXPECT_TRUE(TrackedRank(wrong, 5'000).ratingSpans.empty());
    EXPECT_TRUE(TrackedRank(current, 3'000).ratingSpans.empty());
    EXPECT_TRUE(TrackedRank(ServerRank(1210, 51, kRankBase + 1'000), 5'000).ratingSpans.empty());
    for (int count : {0, 49, 50, 52}) {
        EXPECT_TRUE(TrackedRank(ServerRank(1210, count, kRankBase + 4'000), 5'000).ratingSpans.empty());
    }
    EXPECT_TRUE(TrackedRank(ServerRank(1190, 51, kRankBase + 4'000), 5'000).ratingSpans.empty());
    EXPECT_TRUE(TrackedRank(ServerRank(1200, 51, kRankBase + 4'000), 5'000).ratingSpans.empty());
    const auto valid = TrackedRank(ServerRank(1210, 51, kRankBase + 3'000), 6'000);
    ASSERT_EQ(valid.ratingSpans.size(), 1u);
    ASSERT_EQ(valid.ratingSpans.front().size(), 1u);
    EXPECT_EQ(valid.ratingSpans.front().front().matchGuid, "win");
    EXPECT_TRUE(state->liveMatch->GetSnapshot()->roster.empty());
    EXPECT_EQ(SessionChange("2v2"), std::nullopt);
}

TEST_F(SessionMmrLifecycleTest, TrackedPrefixUpdatesLiveGraphAndLeavesTheNextPollAvailable) {
    SwitchAccount(kOwner);
    const auto win = EndServerGame("win", true, 1, kOwner);
    const auto loss = EndServerGame("loss", false, 2, kOwner);
    ASSERT_TRUE(win.fetchPostMatch);
    ASSERT_TRUE(loss.fetchPostMatch);
    const auto prefix = TrackedRank(ServerRank(1210, 51, kRankBase + 1'500), 3'000);
    ASSERT_EQ(prefix.ratingSpans.size(), 1u);
    ASSERT_EQ(prefix.ratingSpans.front().size(), 2u);
    const auto& next = prefix.ratingSpans.front().back();
    EXPECT_EQ(next.matchGuid, "loss");
    EXPECT_EQ(next.attribution.coverage, database::repository::RatingCoverage::Open);
    EXPECT_EQ(next.attribution.pre.mmr, 1210);
    EXPECT_FALSE(next.attribution.post.mmr);
    EXPECT_EQ(SessionChange("2v2"), 10);
    EXPECT_EQ(Baseline("2v2"), 1200);
    EXPECT_EQ(Graph("2v2"), (std::vector<float>{1210}));
    const auto stale = core->Process({PostMatchResult{*win.fetchPostMatch, 1200, 50, ServerRank(1200, 50, 0), {"ServerA", 11}},
                                      AtMs(4'000)});
    EXPECT_FALSE(stale.retryPostMatch);
    EXPECT_FALSE(state->liveMatch->GetSnapshot()->roster.contains(kOwner));
    const auto pending = core->Process({PostMatchResult{*loss.fetchPostMatch, 1210, 51, ServerRank(1210, 51, kRankBase + 2'500), {"ServerA", 11}},
                                        AtMs(5'000)});
    EXPECT_TRUE(pending.retryPostMatch);
    EXPECT_TRUE(TrackedRank(ServerRank(1201, 52, kRankBase + 2'100), 6'000).ratingSpans.empty());
    const auto fresh = TrackedRank(ServerRank(1201, 52, kRankBase + 5'500), 7'000);
    ASSERT_EQ(fresh.ratingSpans.size(), 1u);
    ASSERT_EQ(fresh.ratingSpans.front().size(), 1u);
    EXPECT_EQ(fresh.ratingSpans.front().front().matchGuid, "loss");
    EXPECT_EQ(SessionChange("2v2"), 1);
    EXPECT_EQ(Baseline("2v2"), 1200);
    EXPECT_EQ(Graph("2v2"), (std::vector<float>{1210, 1201}));
}

TEST_F(SessionMmrLifecycleTest, TrackedObservationBeforeALaterOpeningStillSettlesItsOwnGame) {
    EndServerGame("first", true, 1, kOwner);
    SideEffects second;
    second.saveMatch = true;
    second.saveSnapshot.ratingCapture = MatchRatingCapture{"session", 2};
    second.postMatchMmrRefresh = PostMatchMmrRefresh{
        .primaryId = kOwner, .matchGuid = "second", .playlist = "2v2", .previousMmr = 1210, .previousMatches = 51, .previousMmrIsPlaylistSpecific = true, .won = false, .counterScope = {"ServerA", 11}, .previousRankAtMs = kRankBase + 1'750, .endedAtUnixMs = kRankBase + 2'000};
    core->PrepareEffects(std::move(second));
    const auto prefix = TrackedRank(ServerRank(1210, 51, kRankBase + 1'500), 3'000);
    ASSERT_EQ(prefix.ratingSpans.size(), 1u);
    ASSERT_EQ(prefix.ratingSpans.front().size(), 1u);
    EXPECT_EQ(prefix.ratingSpans.front().front().matchGuid, "first");
    const auto suffix = TrackedRank(ServerRank(1200, 52, kRankBase + 2'500), 4'000);
    ASSERT_EQ(suffix.ratingSpans.size(), 1u);
    ASSERT_EQ(suffix.ratingSpans.front().size(), 1u);
    EXPECT_EQ(suffix.ratingSpans.front().front().matchGuid, "second");
}

TEST_F(SessionMmrLifecycleTest, DelayedTrackedCountUpdatesRecapOnlyAfterTheServerCacheExpires) {
    SwitchAccount(kTracked);
    EndServerGame("win", true, 1, kTracked);
    EndServerGame("loss", false, 2, kTracked);
    RecordCountedGames(2);
    StartNewSession();
    const auto reply = [&](int64_t at) { return TrackedRank(ServerRank(1200, 52, 0), at); };
    EXPECT_TRUE(reply(4'000).ratingSpans.empty());
    EXPECT_TRUE(reply(23'999).ratingSpans.empty());
    EXPECT_EQ(RecapChange("2v2"), std::nullopt);
    const auto settled = reply(24'000);
    ASSERT_TRUE(settled.updateSession);
    EXPECT_EQ(settled.updateSession->account, kTracked);
    EXPECT_EQ(RecapChange("2v2"), 0);
    EXPECT_EQ(Baseline("2v2"), 1200);
    EXPECT_EQ(SessionChange("2v2"), std::nullopt);
    EXPECT_TRUE(reply(45'000).ratingSpans.empty());
}

TEST_F(SessionMmrLifecycleTest, TrackedRefreshRespectsTrackerCountsAndDoesNotPrimeTheRosterCache) {
    SwitchAccount(kTracked);
    EnqueueMatch("tracker", "2v2", true, {1200, 50}, kTracked);
    auto reply = ServerRank(1210, 51, 0);
    EXPECT_TRUE(TrackedRank(reply, 1'000).ratingSpans.empty());
    EXPECT_EQ(SessionChange("2v2"), std::nullopt);
    reply.rankVerificationSource = "Tracker";
    TrackedRank(reply, 2'000);
    EXPECT_EQ(SessionChange("2v2"), 10);
    EXPECT_EQ(Baseline("2v2"), 1200);
    EXPECT_EQ(Graph("2v2"), (std::vector<float>{1210}));
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.roster[kTracked].primaryId = kTracked;
    });
    const auto fetch = core->PrepareEffects(SideEffects{.fetchMmrQueue = {{kTracked, "Player"}}});
    ASSERT_EQ(fetch.fetchMmrQueue.size(), 1u);
    EXPECT_EQ(fetch.fetchMmrQueue.front().first, kTracked);
}

TEST_F(SessionMmrLifecycleTest, TrackedRankNeverClosesAnUnknownOutcomeOrBlocksTheRegularRoster) {
    SideEffects left;
    left.pendingDestroyedMatch = PendingDestroyedMatchMmrRefresh{
        .primaryId = kOwner, .matchGuid = "left", .playlist = "2v2", .previousMmr = 1200, .previousMatches = 50, .previousMmrIsPlaylistSpecific = true, .destroyedAtUnixMs = kRankBase + 1'000, .validCompetitiveMatch = true, .counterScope = {"ServerA", 11}, .previousRankAtMs = kRankBase};
    left.provisionalSaveSnapshot.emplace().ratingCapture = MatchRatingCapture{"session", 1};
    core->PrepareEffects(std::move(left));
    const auto tracked = TrackedRank(ServerRank(1190, 51, kRankBase + 4'000), 5'000);
    EXPECT_TRUE(tracked.ratingSpans.empty());
    EXPECT_FALSE(tracked.saveMatch);
    const auto roster = core->Process({ProfileResult{{.primaryId = kOwner}, ServerRank(1190, 51, kRankBase + 3'000)}, AtMs(6'000)});
    ASSERT_EQ(roster.ratingSpans.size(), 1u);
    ASSERT_EQ(roster.ratingSpans.front().size(), 1u);
    EXPECT_EQ(roster.ratingSpans.front().front().confirmedWin, false);
}

TEST_F(SessionMmrLifecycleTest, UntimedServerRosterNeedsAnAdvancedScopedCount) {
    const auto loss = EndServerGame("loss", false, 1);
    ASSERT_TRUE(loss.fetchPostMatch);
    const auto roster = [&](int64_t arrival, int count, int bucket) {
        auto profile = ServerRank(1191, count, 0);
        profile.counterBuckets.at("2v2") = bucket;
        return core->Process({ProfileResult{{.primaryId = kMe}, std::move(profile)}, AtMs(arrival)});
    };
    EXPECT_TRUE(roster(1'000, 51, 11).ratingSpans.empty());
    EXPECT_TRUE(roster(2'000, 51, 12).ratingSpans.empty());
    EXPECT_TRUE(roster(3'000, 50, 11).ratingSpans.empty());
    const auto settled = roster(4'000, 51, 11);
    ASSERT_EQ(settled.ratingSpans.size(), 1u);
    ASSERT_EQ(settled.ratingSpans.front().size(), 1u);
    const auto& post = settled.ratingSpans.front().front().attribution.post;
    ASSERT_TRUE(post.evidence);
    EXPECT_EQ(post.evidence->count, 51);
    EXPECT_EQ(post.evidence->receivedAtMs, kRankBase + 4'000);
    EXPECT_EQ(SessionChange("2v2"), -9);
    const auto late = core->Process({PostMatchResult{*loss.fetchPostMatch, 1200, 50, ServerRank(1200, 50, 0), {"ServerA", 11}},
                                     AtMs(5'000)});
    EXPECT_TRUE(late.ratingSpans.empty());
    EXPECT_EQ(state->liveMatch->GetSnapshot()->roster.at(kMe).mmr, 1191);
}

TEST_F(SessionMmrLifecycleTest, UntimedServerDuplicatesCannotSettleBeforeCacheExpiry) {
    using namespace std::chrono_literals;
    EndServerGame("win", true, 1);
    const auto loss = EndServerGame("loss", false, 2);
    ASSERT_TRUE(loss.fetchPostMatch);
    auto request = *loss.fetchPostMatch;
    const auto reply = [&](int64_t arrival) {
        auto effects = core->Process({PostMatchResult{request, 1200, 52, ServerRank(1200, 52, 0), {"ServerA", 11}},
                                      AtMs(arrival)});
        --request.retriesRemaining;
        return effects;
    };
    const auto first = reply(4'000);
    ASSERT_TRUE(first.retryPostMatch);
    EXPECT_EQ(first.retryPostMatch->delay, 20s);
    EXPECT_TRUE(first.ratingSpans.empty());
    EXPECT_TRUE(reply(23'999).ratingSpans.empty());
    const auto settled = reply(24'000);
    ASSERT_EQ(settled.ratingSpans.size(), 1u);
    ASSERT_EQ(settled.ratingSpans.front().size(), 2u);
    EXPECT_EQ(settled.ratingSpans.front().front().attribution.post.state, database::repository::RatingSideState::Estimated);
    EXPECT_EQ(settled.ratingSpans.front().back().attribution.post.mmr, 1200);
    EXPECT_EQ(SessionChange("2v2"), 0);
}

TEST_F(SessionMmrLifecycleTest, ObservedRosterTakesPrecedenceOverAnOutstandingUntimedPost) {
    const auto loss = EndServerGame("loss", false, 1);
    ASSERT_TRUE(loss.fetchPostMatch);
    auto request = *loss.fetchPostMatch;
    core->Process({ProfileResult{{.primaryId = kMe}, ServerRank(1200, 50, kRankBase + 2'000)}, AtMs(3'000)});
    const auto future = core->Process({ProfileResult{{.primaryId = kMe}, ServerRank(1191, 51, kRankBase + 60'000)},
                                       AtMs(3'500)});
    EXPECT_TRUE(future.ratingSpans.empty());
    const auto reply = [&](int64_t arrival, int64_t observed) {
        auto effects = core->Process({PostMatchResult{request, 1191, 51, ServerRank(1191, 51, observed), {"ServerA", 11}},
                                      AtMs(arrival)});
        --request.retriesRemaining;
        return effects;
    };
    EXPECT_TRUE(reply(4'000, 0).ratingSpans.empty());
    EXPECT_TRUE(reply(5'000, kRankBase + 1'500).ratingSpans.empty());
    const auto current = state->liveMatch->GetSnapshot();
    EXPECT_EQ(current->roster.at(kMe).rankReceivedAtMs, kRankBase + 2'000);
    EXPECT_EQ(current->roster.at(kMe).mmr, 1200);
    const auto settled = reply(6'000, kRankBase + 5'500);
    ASSERT_EQ(settled.ratingSpans.size(), 1u);
    EXPECT_EQ(SessionChange("2v2"), -9);
}

TEST_F(SessionMmrLifecycleTest, ConfirmedPrefixPreservesItsFollowersFinalPassEstimate) {
    using database::repository::RatingSideState;
    EndServerGame("win", true, 1);
    const auto loss = EndServerGame("loss", false, 2);
    ASSERT_TRUE(loss.fetchPostMatch);
    auto request = *loss.fetchPostMatch;
    request.retriesRemaining = 0;
    const auto prefix = core->Process({PostMatchResult{request, 1210, 51, ServerRank(1210, 51, 0), {"ServerA", 11}},
                                       AtMs(4'000)});
    ASSERT_EQ(prefix.ratingSpans.size(), 1u);
    ASSERT_EQ(prefix.ratingSpans.front().size(), 2u);
    const auto& next = prefix.ratingSpans.front().back();
    EXPECT_EQ(next.matchGuid, "loss");
    EXPECT_EQ(next.attribution.pre.state, RatingSideState::Observed);
    EXPECT_EQ(next.attribution.pre.mmr, 1210);
    EXPECT_EQ(next.attribution.post.state, RatingSideState::Estimated);
    ASSERT_TRUE(next.attribution.post.mmr);
    EXPECT_LT(*next.attribution.post.mmr, 1210);
}

TEST_F(SessionMmrLifecycleTest, ServerChecksUseObservationTimeNotArrivalTime) {
    using namespace std::chrono_literals;
    EndServerGame("win", true, 1);
    const auto loss = EndServerGame("loss", false, 2);
    ASSERT_TRUE(loss.fetchPostMatch);
    auto req = *loss.fetchPostMatch;
    const auto reply = [&](int64_t arrival, int64_t observed, int mmr) {
        auto result = core->Process({PostMatchResult{req, mmr, 52, ServerRank(mmr, 52, observed), {"ServerA", 11}},
                                     AtMs(arrival)});
        --req.retriesRemaining;
        return result;
    };
    const auto first = reply(4'000, kRankBase + 3'000, 1200);
    ASSERT_TRUE(first.retryPostMatch);
    EXPECT_EQ(first.retryPostMatch->delay, 19s);
    EXPECT_TRUE(first.ratingSpans.empty());
    const auto same = reply(10'000, kRankBase + 3'000, 1200);
    ASSERT_TRUE(same.retryPostMatch);
    EXPECT_EQ(same.retryPostMatch->delay, 13s);
    EXPECT_TRUE(same.ratingSpans.empty());
    const auto delayed = core->Process({ProfileResult{{.primaryId = kMe}, ServerRank(1180, 51, kRankBase + 2'500)},
                                        AtMs(12'000)});
    EXPECT_TRUE(delayed.ratingSpans.empty());
    const auto legacy = core->Process({ProfileResult{{.primaryId = kMe}, ServerRank(1203, 52, 0)}, AtMs(18'000)});
    EXPECT_TRUE(legacy.ratingSpans.empty());
    const auto current = state->liveMatch->GetSnapshot();
    EXPECT_EQ(current->roster.at(kMe).rankReceivedAtMs, kRankBase + 3'000);
    EXPECT_EQ(current->roster.at(kMe).mmr, 1200);
    const auto fresh = reply(24'000, kRankBase + 23'000, 1200);
    EXPECT_FALSE(fresh.retryPostMatch);
    ASSERT_EQ(fresh.ratingSpans.size(), 1u);
    ASSERT_EQ(fresh.ratingSpans.front().size(), 2u);
    const auto& post = fresh.ratingSpans.front().back().attribution.post;
    ASSERT_TRUE(post.evidence);
    EXPECT_EQ(post.evidence->receivedAtMs, kRankBase + 23'000);
    EXPECT_EQ(post.mmr, 1200);
}

TEST_F(SessionMmrLifecycleTest, PendingRankCheckStopsAfterTenMinutesAndOnlyForItsOwner) {
    using namespace std::chrono_literals;
    Config::Update([](ConfigData& config) {
        config.custom_api_enabled = true;
        config.account_refresh_token = "fixture";
    },
                   false);
    SideEffects effects;
    effects.pendingDestroyedMatch = PendingDestroyedMatchMmrRefresh{
        .primaryId = kMe, .matchGuid = "left", .playlist = "2v2", .previousMmr = 1200, .previousMatches = 50, .previousMmrIsPlaylistSpecific = true, .destroyedAtUnixMs = kRankBase, .validCompetitiveMatch = true, .counterScope = {"ServerA", 11}, .previousRankAtMs = kRankBase - 1000};
    auto registered = core->PrepareEffects(std::move(effects));
    ASSERT_TRUE(registered.fetchPostMatch);
    auto request = *registered.fetchPostMatch;
    EXPECT_EQ(state->liveMatch->GetSnapshot()->PendingRankStatus(kMe, "left"), PendingRankCheck::Checking);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->PendingRankStatus(kAlt, "left"), PendingRankCheck::Unavailable);
    request.retriesRemaining = 0;
    const auto stale = [&](int64_t ms) {
        return core->Process({PostMatchResult{request, 1200, 50, ServerRank(1200, 50, kRankBase + ms), {"ServerA", 11}},
                              AtMs(ms)});
    };
    const auto nearEnd = stale(574'000);
    ASSERT_TRUE(nearEnd.retryPostMatch);
    EXPECT_EQ(nearEnd.retryPostMatch->delay, 26s);
    EXPECT_FALSE(stale(600'000).retryPostMatch);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->PendingRankStatus(kMe, "left"), PendingRankCheck::Waiting);
    core->Process({MatchResultChosen{"left", true}, AtMs(602'000)});
    EXPECT_EQ(state->liveMatch->GetSnapshot()->PendingRankStatus(kMe, "left"), PendingRankCheck::Unavailable);
}

TEST_F(SessionMmrLifecycleTest, RestoredWorkAndNextGameWaitForFreshRosterEvidence) {
    using namespace std::chrono_literals;
    Config::Update([](ConfigData& config) {
        config.custom_api_enabled = true;
        config.account_refresh_token = "fixture";
    },
                   false);
    MmrReconciler original;
    std::vector<RestorableRatingMatch> restored;
    for (const bool usable : {false, true}) {
        const std::string guid = usable ? "recoverable" : "no-counter";
        const std::string account = usable ? kMe : kAlt;
        original.EnqueuePendingDestroyedMatch(
            {.primaryId = account, .matchGuid = guid, .playlist = "2v2", .previousMmr = 1200, .previousMatches = usable ? 50 : -1, .previousMmrIsPlaylistSpecific = true, .destroyedAtUnixMs = kRankBase, .validCompetitiveMatch = true, .counterScope = {"ServerA", 11}, .previousRankAtMs = kRankBase - 1000}, 1);
        original.SetCapture(guid, MatchRatingCapture{account, 1});
        const auto* saved = original.GetRecord(guid);
        ASSERT_NE(saved, nullptr);
        restored.push_back({{*saved->capture, guid, account, saved->attribution}, "Hero", kRankBase, {}, 0});
    }
    core->ResumeRatingWork(std::move(restored));
    const auto status = [&] { return state->liveMatch->GetSnapshot()->PendingRankStatus(kMe, "recoverable"); };
    EXPECT_EQ(status(), PendingRankCheck::Waiting);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->PendingRankStatus(kAlt, "no-counter"), PendingRankCheck::Unavailable);

    MMRRequest req{.primaryId = kMe};
    const auto roster = [&](int64_t arrival, int64_t observed, int mmr, int count) {
        return core->Process({ProfileResult{req, ServerRank(mmr, count, observed)}, AtMs(arrival)});
    };
    const auto old = roster(2'000, kRankBase - 500, 1191, 51);
    EXPECT_TRUE(old.ratingSpans.empty());
    ASSERT_TRUE(old.retryRoster);
    EXPECT_EQ(old.retryRoster->notBefore, AtMs(19'500).steady);
    EXPECT_EQ(status(), PendingRankCheck::Checking);
    req = *old.retryRoster;
    const auto legacy = roster(19'500, 0, 1191, 51);
    EXPECT_TRUE(legacy.ratingSpans.empty());
    ASSERT_TRUE(legacy.retryRoster);
    req = *legacy.retryRoster;
    const auto exhausted = roster(39'500, kRankBase + 39'000, 1200, 50);
    EXPECT_FALSE(exhausted.retryRoster);
    EXPECT_EQ(status(), PendingRankCheck::Waiting);

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.inMatch = true;
        match.playlistId = 11;
        match.matchGuid = "next";
    });
    auto fetch = core->PrepareEffects(SideEffects{.fetchMmrQueue = {{kMe, "Hero"}}});
    EXPECT_FALSE(fetch.fetchMmrQueue.empty());
    EXPECT_EQ(status(), PendingRankCheck::Checking);
    req = MMRRequest{.primaryId = kMe};
    const auto repeated = roster(42'000, kRankBase + 39'000, 1200, 50);
    ASSERT_TRUE(repeated.retryRoster);
    EXPECT_EQ(repeated.retryRoster->notBefore, AtMs(59'000).steady);
    req = *repeated.retryRoster;
    const auto fresh = roster(60'000, kRankBase + 59'000, 1191, 51);
    ASSERT_EQ(fresh.ratingSpans.size(), 1u);
    ASSERT_EQ(fresh.ratingSpans.front().size(), 1u);
    EXPECT_EQ(fresh.ratingSpans.front().front().confirmedWin, false);
    EXPECT_FALSE(fresh.retryRoster);
    EXPECT_EQ(status(), PendingRankCheck::Unavailable);
    const auto snap = state->liveMatch->GetSnapshot();
    ASSERT_TRUE(snap->preMatchMmrByGuid.contains("next"));
    const auto& baseline = snap->preMatchMmrByGuid.at("next");
    EXPECT_EQ(baseline.playlistMmrs.at("2v2"), 1191);
    EXPECT_EQ(baseline.receivedAtMs, kRankBase + 59'000);
}

TEST_F(SessionMmrLifecycleTest, ConsecutiveSessionsMeasureFromTheirOwnStartingMmr) {
    PublishRoster({{"2v2", {1200, 50}}});
    PlayMatch("s1-g1", "2v2", true, {1200, 50}, {1210, 51});
    PlayMatch("s1-g2", "2v2", true, {1210, 51}, {1220, 52});
    ASSERT_EQ(SessionChange("2v2"), 20);

    StartNewSession();
    EXPECT_EQ(SessionChange("2v2"), std::nullopt);
    EXPECT_EQ(TotalChange(), 0);

    PublishRoster({{"2v2", {1220, 52}}});
    EXPECT_EQ(SessionChange("2v2"), std::nullopt);

    PlayMatch("s2-g1", "2v2", false, {1220, 52}, {1211, 53});
    EXPECT_EQ(SessionChange("2v2"), -9);
    EXPECT_EQ(TotalChange(), -9);

    PlayMatch("s2-g2", "2v2", true, {1211, 53}, {1220, 54});
    EXPECT_EQ(SessionChange("2v2"), 0);

    PlayMatch("s2-g3", "2v2", true, {1220, 54}, {1231, 55});
    EXPECT_EQ(SessionChange("2v2"), 11);
    EXPECT_EQ(Baseline("2v2"), 1220);
    EXPECT_EQ(Graph("2v2"), (std::vector<float>{1220.0f, 1211.0f, 1220.0f, 1231.0f}));
}

TEST_F(SessionMmrLifecycleTest, NewSessionGraphStartsWithoutPreviousSessionPoints) {
    PublishRoster({{"2v2", {1200, 50}}, {"3v3", {900, 100}}});
    PlayMatch("s1-g1", "2v2", true, {1200, 50}, {1210, 51});
    PlayMatch("s1-g2", "3v3", true, {900, 100}, {909, 101});
    const auto previous = state->liveMatch->GetSnapshot()->sessionGraph;

    StartNewSession();
    const auto reset = state->liveMatch->GetSnapshot()->sessionGraph;
    EXPECT_TRUE(reset->accounts.empty());
    EXPECT_NE(reset, previous);
    EXPECT_GT(reset->sessionGeneration, previous->sessionGeneration);
    EXPECT_EQ(RawGraphValues(previous->FindPlaylist("2v2")), (std::vector<float>{1200.0f, 1210.0f}));
    StartNewSession();
    const auto emptyReset = state->liveMatch->GetSnapshot()->sessionGraph;
    EXPECT_TRUE(emptyReset->accounts.empty());
    EXPECT_NE(emptyReset, reset);
    EXPECT_GT(emptyReset->sessionGeneration, reset->sessionGeneration);

    PublishRoster({{"2v2", {1210, 51}}, {"3v3", {909, 101}}});
    PlayMatch("s2-g1", "2v2", false, {1210, 51}, {1201, 52});
    EXPECT_EQ(Graph("2v2"), (std::vector<float>{1210.0f, 1201.0f}));
    EXPECT_EQ(Graph("3v3"), (std::vector<float>{909.0f}));
    const auto points = PlaylistMatchPoints(*state, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].matchGuid, "s2-g1");
    const auto graph = state->liveMatch->GetSnapshot()->sessionGraph;
    EXPECT_EQ(graph->FindPlaylist("2v2")->raw.at(1).matchGuid, "s2-g1");
}

TEST_F(SessionMmrLifecycleTest, EachPlaylistKeepsAnIndependentSessionBaseline) {
    PublishRoster({{"2v2", {1200, 50}}, {"3v3", {900, 100}}});
    PlayMatch("twos-1", "2v2", true, {1200, 50}, {1209, 51});
    PlayMatch("threes-1", "3v3", false, {900, 100}, {891, 101});
    PlayMatch("twos-2", "2v2", true, {1209, 51}, {1218, 52});

    EXPECT_EQ(SessionChange("2v2"), 18);
    EXPECT_EQ(SessionChange("3v3"), -9);
    EXPECT_EQ(TotalChange(), 9);

    StartNewSession();
    PlayMatch("ones-1", "1v1", false, {700, 20}, {690, 21});
    PlayMatch("threes-2", "3v3", true, {891, 101}, {900, 102});

    EXPECT_EQ(SessionChange("1v1"), -10);
    EXPECT_EQ(SessionChange("3v3"), 9);
    EXPECT_EQ(SessionChange("2v2"), std::nullopt);
    EXPECT_EQ(Baseline("1v1"), 700);
    EXPECT_EQ(Baseline("3v3"), 891);
    EXPECT_EQ(TotalChange(), -1);
}

TEST_F(SessionMmrLifecycleTest, SwitchingAccountsNeverMixesSessionMmr) {
    PublishRoster({{"2v2", {1200, 50}}});
    PlayMatch("me-win", "2v2", true, {1200, 50}, {1220, 51});
    PlayMatch("me-pending", "2v2", false, {1220, 51}, {1220, 51});
    ASSERT_EQ(SessionChange("2v2"), 20);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->sessionTotals.rating->ranked,
              (SessionRating::Change{SessionRating::Status::Partial, 20, 1, 2}));

    SwitchAccount(kAlt);
    EXPECT_EQ(SessionChange("2v2"), std::nullopt);
    EXPECT_EQ(TotalChange(), 0);
    EXPECT_TRUE(Graph("2v2").empty());

    PublishRoster({{"2v2", {1500, 300}}}, kAlt);
    PlayMatch("alt-loss", "2v2", false, {1500, 300}, {1491, 301}, kAlt);
    EXPECT_EQ(SessionChange("2v2"), -9);
    EXPECT_EQ(Graph("2v2"), (std::vector<float>{1500.0f, 1491.0f}));

    SwitchAccount(kMe);
    EXPECT_EQ(SessionChange("2v2"), 20);
    EXPECT_EQ(TotalChange(), 20);
    const auto points = PlaylistMatchPoints(*state, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_EQ(points[1].matchGuid, "me-pending");
    EXPECT_EQ(points[1].mmr, 1211);
    EXPECT_FALSE(points[1].trackerCovered);

    ranks->Reply("me-pending", 1212, 52);
    EXPECT_EQ(SessionChange("2v2"), 12);
}

TEST_F(SessionMmrLifecycleTest, ProfileFetchedBeforeTheResetCannotSeedTheNewSession) {
    PublishRoster({{"2v2", {1200, 50}}});
    const uint64_t previousSession = state->liveMatch->GetSnapshot()->sessionGeneration;
    StartNewSession();

    PublishRoster({{"2v2", {1210, 51}}}, kMe, previousSession);
    EXPECT_TRUE(Graph("2v2").empty());
    EXPECT_EQ(Baseline("2v2"), std::nullopt);
    EXPECT_EQ(SessionChange("2v2"), std::nullopt);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->roster.at(kMe).playlists.at("2v2"), 1210);
    PublishRoster({{"2v2", {1220, 52}}});
    PlayMatch("s2-g1", "2v2", false, {1220, 52}, {1211, 53});
    EXPECT_EQ(Baseline("2v2"), 1220);
    EXPECT_EQ(SessionChange("2v2"), -9);
}

TEST_F(SessionMmrLifecycleTest, PreviousSessionMatchConfirmedLateOnlyStartsTheNewSession) {
    PublishRoster({{"2v2", {1200, 50}}});
    PlayMatch("s1-g1", "2v2", true, {1200, 50}, {1210, 51});
    EnqueueMatch("s1-g2", "2v2", true, {1210, 51});
    StartNewSession();

    PublishRoster({{"2v2", {1210, 51}}});
    EXPECT_TRUE(Graph("2v2").empty());
    EXPECT_EQ(Baseline("2v2"), std::nullopt);

    ranks->Reply("s1-g2", 1220, 52);
    EXPECT_EQ(Baseline("2v2"), 1220);
    EXPECT_EQ(Graph("2v2"), (std::vector<float>{1220.0f}));
    EXPECT_TRUE(PlaylistMatchPoints(*state, "2v2").empty());
    EXPECT_EQ(SessionChange("2v2"), std::nullopt);

    PlayMatch("s2-g1", "2v2", false, {1220, 52}, {1211, 53});
    EXPECT_EQ(SessionChange("2v2"), -9);
    EXPECT_EQ(Graph("2v2"), (std::vector<float>{1220.0f, 1211.0f}));
}

TEST_F(SessionMmrLifecycleTest, LateOldBoundaryDoesNotSeedPastAGuidlessNewGame) {
    EnqueueMatch("old", "2v2", true, {1200, 50});
    StartNewSession();
    SideEffects terminal;
    terminal.saveMatch = true;
    terminal.saveSnapshot.myPrimaryId = kMe;
    terminal.saveSnapshot.playlistId = 11;
    terminal.saveSnapshot.validResult = true;
    ranks->Prepare(std::move(terminal));

    ranks->Reply("old", 1209, 51);
    EXPECT_TRUE(Graph("2v2").empty());
    EXPECT_EQ(Baseline("2v2"), std::nullopt);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->sessionTotals.rating->ranked.status, SessionRating::Status::Unknown);
}

TEST_F(SessionMmrLifecycleTest, NewSessionMatchBehindUnpublishedPreviousSessionMatch) {
    PublishRoster({{"2v2", {1200, 50}}});
    EnqueueMatch("s1-g1", "2v2", true, {1200, 50});
    StartNewSession();

    EnqueueMatch("s2-g1", "2v2", false, {1210, 51});
    ranks->Reply("s2-g1", 1201, 52);

    const auto points = PlaylistMatchPoints(*state, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].matchGuid, "s2-g1");
    EXPECT_EQ(points[0].matchDelta, -9);
    EXPECT_FALSE(points[0].deltaEstimated);
    EXPECT_EQ(Baseline("2v2"), 1210);
    EXPECT_EQ(SessionChange("2v2"), -9);
}

TEST_F(SessionMmrLifecycleTest, StaleSnapshotBehindPreviousSessionMatchIsNotABaseline) {
    PublishRoster({{"2v2", {1200, 50}}});
    EnqueueMatch("s1-g1", "2v2", true, {1200, 50});
    StartNewSession();

    EnqueueMatch("s2-g1", "2v2", false, {1200, 50});
    ranks->Reply("s2-g1", 1201, 52);

    const auto points = PlaylistMatchPoints(*state, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].mmr, 1201);
    EXPECT_TRUE(points[0].matchDelta);
    EXPECT_TRUE(points[0].deltaEstimated);
    EXPECT_EQ(Baseline("2v2"), std::nullopt);
    EXPECT_EQ(SessionChange("2v2"), std::nullopt);
    EXPECT_EQ(TotalChange(), 0);
}

TEST_F(SessionMmrLifecycleTest, MissingPreMatchRatingNeverBecomesTheBaseline) {
    EnqueueMatch("no-pre", "2v2", false, {0, -1});
    ranks->Reply("no-pre", 1211, 53);

    EXPECT_EQ(Graph("2v2"), (std::vector<float>{1211.0f}));
    EXPECT_EQ(Baseline("2v2"), std::nullopt);
    EXPECT_EQ(SessionChange("2v2"), std::nullopt);
    EXPECT_EQ(TotalChange(), 0);

    ranks->Reply("no-pre", 1211, 54);
    PublishRoster({{"2v2", {1211, 54}}});
    EXPECT_EQ(Baseline("2v2"), std::nullopt);
    EXPECT_EQ(SessionChange("2v2"), std::nullopt);
    EXPECT_EQ(TotalChange(), 0);
}
TEST_F(SessionMmrLifecycleTest, ProfileFetchedMidSessionAfterMatchCompletedNeverBecomesBaseline) {
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.sessionGamemodes["2v2"].total = 1;
        ms.sessionGamemodes["2v2"].losses = 1;
    });
    PublishRoster({{"2v2", {982, 50}}});
    EXPECT_EQ(Baseline("2v2"), std::nullopt);
    EXPECT_EQ(SessionChange("2v2"), std::nullopt);
}

TEST_F(SessionMmrLifecycleTest, BestPlaylistMmrIsNeverUsedAsAPlaylistBaseline) {
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.roster[kMe] = PlayerData{.primaryId = kMe, .name = "Player", .mmr = 1500};
    });
    EnqueueMatch("unknown-twos", "2v2", true, {0, -1});
    ranks->Reply("unknown-twos", 0, -1);
    EXPECT_TRUE(PlaylistMatchPoints(*state, "2v2").empty());

    ranks->Reply("unknown-twos", 900, 31);
    EXPECT_EQ(Baseline("2v2"), std::nullopt);
    EXPECT_EQ(SessionChange("2v2"), std::nullopt);
    EXPECT_EQ(TotalChange(), 0);
}

TEST_F(SessionMmrLifecycleTest, UnattachedProfileDoesNotReconstructMissingPreMatchCount) {
    PublishRoster({{"2v2", {1220, 52}}});
    StartNewSession();

    EnqueueMatch("s2-g1", "2v2", false, {0, -1});
    ranks->Reply("s2-g1", 1211, 53);

    EXPECT_EQ(Baseline("2v2"), std::nullopt);
    EXPECT_EQ(SessionChange("2v2"), std::nullopt);
    const auto points = PlaylistMatchPoints(*state, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_FALSE(points[0].trackerCovered);
    EXPECT_TRUE(points[0].valueEstimated);
}

TEST_F(SessionMmrLifecycleTest, UntrackedMatchesInvalidateTheReconstructedBaseline) {
    PublishRoster({{"2v2", {1220, 52}}});
    StartNewSession();

    EnqueueMatch("s2-g1", "2v2", false, {0, -1});
    ranks->Reply("s2-g1", 1211, 55);

    EXPECT_EQ(Baseline("2v2"), std::nullopt);
    EXPECT_EQ(SessionChange("2v2"), std::nullopt);
    EXPECT_EQ(TotalChange(), 0);
}

TEST_F(SessionMmrLifecycleTest, CachedRosterRestoresStreaksUntilAFreshProfileReplacesThem) {
    MMRRequest request{.primaryId = kMe, .sessionGeneration = state->liveMatch->GetSnapshot()->sessionGeneration};
    auto profile = ServerRank(1200, 50, kRankBase);
    profile.playlistStreaks["2v2"] = -3;
    core->Process({ProfileResult{request, std::move(profile)}, AtMs(1'000)});
    EXPECT_EQ(state->liveMatch->GetSnapshot()->roster.at(kMe).playlistStreaks.at("2v2"), -3);

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.roster[kMe] = PlayerData{.primaryId = kMe};
    });
    const auto fetch = core->PrepareEffects(SideEffects{.fetchMmrQueue = {{kMe, "Player"}}});
    EXPECT_TRUE(fetch.fetchMmrQueue.empty());
    EXPECT_EQ(state->liveMatch->GetSnapshot()->roster.at(kMe).StreakFor("2v2"), -3);

    PublishRoster({{"2v2", {1210, 51}}});
    const auto snapshot = state->liveMatch->GetSnapshot();
    EXPECT_EQ(snapshot->roster.at(kMe).rankVerificationSource, "Tracker");
    EXPECT_EQ(snapshot->roster.at(kMe).StreakFor("2v2"), 0);
}

TEST_F(SessionMmrLifecycleTest, NewSessionFetchesAFreshProfileInsteadOfTheCachedOne) {
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.roster[kMe] = PlayerData{.primaryId = kMe, .name = "Player"};
    });
    PublishRoster({{"2v2", {1220, 52}}});
    SideEffects request;
    request.fetchMmrQueue.emplace_back(kMe, "Player");
    EXPECT_TRUE(core->PrepareEffects(request).fetchMmrQueue.empty());

    StartNewSession();
    EXPECT_EQ(core->PrepareEffects(std::move(request)).fetchMmrQueue.size(), 1u);
}

TEST_F(SessionMmrLifecycleTest, RestartedAppStartsTrackingFromItsFirstProfile) {
    PublishRoster({{"2v2", {1200, 50}}});
    PlayMatch("run1-g1", "2v2", true, {1200, 50}, {1220, 51});
    ASSERT_EQ(SessionChange("2v2"), 20);

    ResetCore();
    EXPECT_EQ(SessionChange("2v2"), std::nullopt);
    EXPECT_TRUE(Graph("2v2").empty());

    PublishRoster({{"2v2", {1220, 51}}});
    PlayMatch("run2-g1", "2v2", false, {1220, 51}, {1211, 52});
    EXPECT_EQ(Baseline("2v2"), 1220);
    EXPECT_EQ(SessionChange("2v2"), -9);
    EXPECT_EQ(Graph("2v2"), (std::vector<float>{1220.0f, 1211.0f}));
}

TEST_F(SessionMmrLifecycleTest, LateConfirmationFinishesTheEndedSessionRecap) {
    PublishRoster({{"2v2", {1200, 50}}});
    PlayMatch("s1-g1", "2v2", true, {1200, 50}, {1210, 51});
    PlayMatch("s1-g2", "2v2", true, {1210, 51}, {1210, 51});
    RecordCountedGames(2);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->sessionTotals.rating->ranked,
              (SessionRating::Change{SessionRating::Status::Partial, 10, 1, 2}));
    StartNewSession();
    EXPECT_EQ(state->liveMatch->GetSnapshot()->lastSessionRecap.totals.rating->ranked,
              (SessionRating::Change{SessionRating::Status::Unknown, std::nullopt, 1, 2}));

    ranks->Reply("s1-g2", 1222, 52);
    EXPECT_EQ(RecapChange("2v2"), 22);
    EXPECT_EQ(RecapTotal(), 22);
    EXPECT_EQ(Baseline("2v2"), 1222);
    EXPECT_EQ(SessionChange("2v2"), std::nullopt);
}

TEST_F(SessionMmrLifecycleTest, RecapAndNewBaselineWaitForTheEndedSessionsLastMatch) {
    PublishRoster({{"2v2", {1200, 50}}});
    PlayMatch("s1-g1", "2v2", true, {1200, 50}, {1200, 50});
    PlayMatch("s1-g2", "2v2", false, {1210, 51}, {1200, 50});
    RecordCountedGames(2);
    StartNewSession();
    EXPECT_EQ(state->liveMatch->GetSnapshot()->lastSessionRecap.totals.rating->ranked.status,
              SessionRating::Status::Unknown);

    ranks->Reply("s1-g1", 1210, 51);
    EXPECT_EQ(RecapTotal(), 0);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->lastSessionRecap.totals.rating->ranked.status,
              SessionRating::Status::Unknown);
    EXPECT_EQ(Baseline("2v2"), std::nullopt);
    EXPECT_TRUE(Graph("2v2").empty());

    ranks->Reply("s1-g2", 1201, 52);
    EXPECT_EQ(RecapChange("2v2"), 1);
    EXPECT_EQ(RecapTotal(), 1);
    EXPECT_EQ(Baseline("2v2"), 1201);
}

TEST_F(SessionMmrLifecycleTest, OlderSessionConfirmationNeverRewritesANewerRecap) {
    PublishRoster({{"2v2", {1200, 50}}});
    EnqueueMatch("s1-g1", "2v2", true, {1200, 50});
    RecordCountedGames(1);
    StartNewSession();

    PublishRoster({{"3v3", {900, 100}}});
    PlayMatch("s2-g1", "3v3", true, {900, 100}, {909, 101});
    RecordCountedGames(1);
    StartNewSession();
    ASSERT_EQ(RecapChange("3v3"), 9);

    ranks->Reply("s1-g1", 1210, 51);
    EXPECT_EQ(RecapChange("2v2"), std::nullopt);
    EXPECT_EQ(RecapTotal(), 9);
}

TEST_F(SessionMmrLifecycleTest, ThreeMatchesThenSimulatedClosePersistsSessionAndLinksMatches) {
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));

    PublishRoster({{"2v2", {1200, 50}}});

    auto saveAndPlay = [&](const std::string& guid, bool won, Rating pre, Rating post, int goals, int saves, int64_t tsSec) {
        MatchSaveSnapshot snap;
        snap.arenaName = "DFH Stadium";
        snap.matchGuid = guid;
        snap.playlistId = 11;
        snap.gamemode = "2v2";
        snap.myTeam = 0;
        snap.winnerTeam = won ? 0 : 1;
        snap.validResult = true;
        snap.score[0] = won ? 3 : 1;
        snap.score[1] = won ? 1 : 3;
        snap.myPrimaryId = kMe;
        snap.endedAtUnixMs = tsSec * 1000;
        snap.roster[kMe] = PlayerData{
            .primaryId = kMe, .name = "Player", .team = 0, .mmr = pre.mmr, .goals = goals, .saves = saves, .shots = goals + 1};
        snap.roster["Steam|opp"] = PlayerData{.primaryId = "Steam|opp", .name = "Opp", .team = 1, .mmr = pre.mmr};
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [won, goals, saves, tsSec, guid](MatchState& ms) {
            if (won)
                ms.sessionTotals.wins++;
            else
                ms.sessionTotals.losses++;
            ms.sessionTotals.goals += goals;
            ms.sessionTotals.saves += saves;
            ms.sessionGamemodes["2v2"].wins += won ? 1 : 0;
            ms.sessionGamemodes["2v2"].losses += won ? 0 : 1;
            ms.sessionGamemodes["2v2"].total++;
            if (ms.sessionStartedAtUnix == 0) ms.sessionStartedAtUnix = tsSec;
            ms.lastMatchEndedAtUnix = tsSec;
            ms.sessionMatchGuids.push_back(guid);
        });
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& ms) {
            snap.ratingCapture = MatchRatingCapture{ms.RatingGeneration(kMe),
                                                    static_cast<int64_t>(ms.sessionMatchGuids.size())};
        });
        SideEffects effects;
        effects.saveMatch = true;
        effects.saveSnapshot = std::move(snap);
        effects.postMatchMmrRefresh = PostMatchMmrRefresh{kMe, "Player", guid, "2v2", pre.mmr, pre.matches, true, won};
        SeedTrackerBoundary(*effects.postMatchMmrRefresh);
        auto prepared = ranks->Prepare(std::move(effects));
        db->SaveMatch(prepared.saveSnapshot, std::nullopt);
        const auto confirmed = ranks->Reply(guid, post.mmr, post.matches);
        ASSERT_EQ(confirmed.ratingSpans.size(), 1u);
        ASSERT_TRUE(db->ApplyRatingSpan(confirmed.ratingSpans.front()));
    };

    saveAndPlay("s1-m1", true, {1200, 50}, {1210, 51}, 2, 1, 1700000100);
    saveAndPlay("s1-m2", false, {1210, 51}, {1201, 52}, 1, 2, 1700000400);
    saveAndPlay("s1-m3", true, {1201, 52}, {1212, 53}, 3, 1, 1700000700);

    StartNewSession();
    auto snap = state->liveMatch->GetSnapshot();
    ASSERT_TRUE(snap->lastSessionRecap.valid);
    const int64_t sessionId = db->SaveSession(snap->lastSessionRecap);
    ASSERT_GT(sessionId, 0);

    const auto sessions = db->ListSessions(kMe, 0, 10);
    ASSERT_EQ(sessions.size(), 1u);
    EXPECT_EQ(sessions[0].id, sessionId);
    EXPECT_EQ(sessions[0].totals.wins, 2);
    EXPECT_EQ(sessions[0].totals.losses, 1);
    EXPECT_EQ(sessions[0].totals.goals, 6);
    EXPECT_EQ(sessions[0].totals.saves, 4);
    ASSERT_TRUE(sessions[0].totals.mmrChangeByPlaylist.count("2v2"));
    EXPECT_EQ(sessions[0].totals.mmrChangeByPlaylist.at("2v2"), 12);
    EXPECT_EQ(sessions[0].source, "live");

    const SessionRecap loaded = db->GetSession(sessionId);
    ASSERT_TRUE(loaded.valid);
    EXPECT_EQ(loaded.totals.wins, 2);
    EXPECT_EQ(loaded.totals.losses, 1);
    EXPECT_EQ(loaded.totals.goals, 6);
    EXPECT_EQ(loaded.NetMmrChange(), 12);

    sqlite3_stmt* stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db->GetRawDb(), "SELECT COUNT(*) FROM Matches WHERE session_id = ?;", -1, &stmt, nullptr),
              SQLITE_OK);
    sqlite3_bind_int64(stmt, 1, sessionId);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int(stmt, 0), 3);
    sqlite3_finalize(stmt);
}

TEST_F(SessionMmrLifecycleTest, InactivityCloseAfterTwoHoursSavesSessionWithoutResetOnClose) {
    Config::Update([](ConfigData& config) { config.reset_session_on_close = false; }, false);
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.sessionTotals.wins = 3;
        ms.sessionTotals.losses = 1;
        ms.sessionStartedAtUnix = 1700000000;
        ms.lastMatchEndedAtUnix = 1700001200;
    });
    SessionTimestamp stamp{std::chrono::steady_clock::now(),
                           std::chrono::system_clock::time_point(std::chrono::seconds(1700001200 + Insights::kSessionGapSeconds))};
    EXPECT_FALSE(core->Process({TelemetryDisconnected{}, stamp}).persistSession);
    stamp.wall += std::chrono::seconds(1);
    auto effects = core->Process({TelemetryDisconnected{}, stamp});
    ASSERT_TRUE(effects.persistSession);
    EffectRouter::Route(std::move(effects), db, nullptr, nullptr, nullptr, state);

    auto snap = state->liveMatch->GetSnapshot();
    ASSERT_TRUE(snap->lastSessionRecap.valid);
    EXPECT_EQ(snap->lastSessionRecap.endedAtUnix, 1700001200);
    EXPECT_EQ(snap->sessionTotals.wins, 0);
    EXPECT_EQ(snap->recapSequence, 0u);
    db->StopAndDrain();
    const auto sessions = db->ListSessions(kMe, 0, 10);
    ASSERT_EQ(sessions.size(), 1u);
    EXPECT_EQ(sessions[0].totals.wins, 3);
    EXPECT_EQ(sessions[0].totals.losses, 1);
}

TEST_F(SessionMmrLifecycleTest, NewMatchAfterIdleGapClosesPreviousSessionWhileConnected) {
    Config::Update([](ConfigData& config) { config.reset_session_on_close = false; }, false);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.sessionTotals.wins = 2;
        ms.sessionTotals.losses = 1;
        ms.sessionStartedAtUnix = 1700000000;
        ms.lastMatchEndedAtUnix = 1700001200;
    });
    const uint64_t generation = state->liveMatch->GetSnapshot()->sessionGeneration;

    core->Process({TelemetryEvents::MatchCreatedEvent{.matchGuid = "after-gap"},
                   {std::chrono::steady_clock::now(),
                    std::chrono::system_clock::time_point{std::chrono::seconds(1700001200 + Insights::kSessionGapSeconds + 60)}}});

    const auto snap = state->liveMatch->GetSnapshot();
    EXPECT_TRUE(snap->inMatch);
    ASSERT_TRUE(snap->lastSessionRecap.valid);
    EXPECT_EQ(snap->lastSessionRecap.totals.wins, 2);
    EXPECT_EQ(snap->lastSessionRecap.endedAtUnix, 1700001200);
    EXPECT_EQ(snap->sessionTotals.wins, 0);
    EXPECT_EQ(snap->sessionGeneration, generation + 1);
}

TEST_F(SessionMmrLifecycleTest, LateProfileForDepartedPlayerDoesNotRecreateRosterEntry) {
    const std::string departed = "Epic|departed";
    const std::string present = "Epic|present";
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& ms) {
        ms.roster[present] = PlayerData{.primaryId = present, .name = "Present", .team = 1};
    });
    const uint64_t oldGeneration = state->liveMatch->GetSnapshot()->sessionGeneration;
    PublishRoster({{"2v2", {1300, 80}}}, departed);
    StartNewSession();
    PublishRoster({{"2v2", {1350, 90}}}, present, oldGeneration);
    PublishRoster({{"2v2", {1250, 60}}});

    auto endSnap = state->liveMatch->GetSnapshot();
    EXPECT_EQ(endSnap->roster.count(departed), 0u);
    ASSERT_EQ(endSnap->roster.count(present), 1u);
    EXPECT_FALSE(endSnap->roster.at(present).fetched);
    ASSERT_EQ(endSnap->roster.count(kMe), 1u);
    EXPECT_EQ(endSnap->roster.at(kMe).playlists.at("2v2"), 1250);
}
