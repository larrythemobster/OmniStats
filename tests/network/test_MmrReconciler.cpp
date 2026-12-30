#include <gtest/gtest.h>
#include "network/mmr/MmrReconciler.hpp"
#include "ScriptedRanks.hpp"

using database::repository::RatingCoverage;
using database::repository::RatingSideState;

namespace {

    MMRRequest MakeRequest(const std::string& matchGuid,
                           const std::string& playlist = "2v2",
                           int previousMmr = 1200,
                           int previousMatches = 50,
                           bool won = true,
                           const std::string& primaryId = "Steam|123",
                           uint64_t sessionGen = 1) {
        MMRRequest req;
        req.matchGuid = matchGuid;
        req.playlist = playlist;
        req.previousMmr = previousMmr;
        req.previousMatches = previousMatches;
        req.previousMmrIsPlaylistSpecific = true;
        req.won = won;
        req.resultKnown = true;
        req.primaryId = primaryId;
        req.sessionGeneration = sessionGen;
        return req;
    }

} // namespace

TEST(MmrReconcilerTest, TrackerLagCreatesProvisionalThenReplacesWithConfirmed) {
    MmrReconciler reconciler;
    const std::string matchGuid = "lagged-match";
    reconciler.EnqueuePostMatch("Steam|123", matchGuid, "2v2", 1200, 50, true, true, 1);
    reconciler.SetCapture(matchGuid, MatchRatingCapture{"generation", 1});

    const auto req = MakeRequest(matchGuid, "2v2", 1200, 50, true);

    // 1. Initial poll returns stale data (Tracker hasn't updated yet)
    auto staleResult = reconciler.ReconcileTrackerResponse(req, 1200, 50, {}, 1, "Steam|123", false, false);
    EXPECT_FALSE(staleResult.applied);
    EXPECT_TRUE(staleResult.updates.empty());

    // 2. Provisional point is generated while waiting for Tracker
    auto provResult = reconciler.EnsureProvisionalPoint(req, 1200, 1200, {}, 1200);
    EXPECT_TRUE(provResult.applied);
    ASSERT_TRUE(provResult.attribution);
    EXPECT_EQ(provResult.attribution->post.mmr, 1209);
    EXPECT_EQ(provResult.capturedCount, 50);
    ASSERT_TRUE(provResult.pendingWrite);
    EXPECT_EQ(provResult.pendingWrite->matchGuid, matchGuid);
    EXPECT_EQ(provResult.pendingWrite->attribution.post.mmr, 1209);

    // 3. Second poll still lagged; provisional point is not duplicated
    auto stillLagged = reconciler.ReconcileTrackerResponse(req, 1200, 50, {}, 1, "Steam|123", false, false);
    EXPECT_FALSE(stillLagged.applied);

    // 4. Tracker lag resolves: matchesPlayed increments and confirmed MMR is published
    const float tail[] = {1209.0f};
    const auto rating = [&](std::string_view guid) -> std::optional<GraphRating> {
        if (guid == matchGuid) return GraphRating{1209, true};
        return std::nullopt;
    };
    auto confirmedResult = reconciler.ReconcileTrackerResponse(req, 1211, 51, tail, 1, "Steam|123", false, false, rating);
    EXPECT_TRUE(confirmedResult.applied);
    EXPECT_TRUE(confirmedResult.allPendingCovered);
    ASSERT_EQ(confirmedResult.updates.size(), 1u);
    EXPECT_EQ(confirmedResult.updates[0].matchGuid, matchGuid);
    const auto& post = confirmedResult.updates[0].attribution.post;
    EXPECT_EQ(post.mmr, 1211);
    ASSERT_TRUE(post.evidence);
    EXPECT_EQ(post.evidence->count, 51);
    EXPECT_EQ(post.state, RatingSideState::Observed);
    ASSERT_EQ(confirmedResult.span.size(), 1u);
    EXPECT_EQ(confirmedResult.span[0].matchGuid, matchGuid);
    EXPECT_EQ(confirmedResult.span[0].attribution.post.mmr, 1211);
}

TEST(MmrReconcilerTest, ConfirmedRatingReplacesTheProvisionalMatchPoint) {
    SessionState state("Steam|123");
    SessionCore core(state);
    ScriptedRanks ranks(core, state);
    const std::string matchGuid = "provisional-match";
    SideEffects effects;
    effects.postMatchMmrRefresh = PostMatchMmrRefresh{"Steam|123", "Player", matchGuid, "2v2", 1200, 50, true, true, true};
    SeedTrackerBoundary(*effects.postMatchMmrRefresh);
    ranks.Prepare(std::move(effects));
    const auto previous = state.liveMatch->GetSnapshot()->sessionGraph;
    const auto* provisional = previous->FindPlaylist("2v2");
    ASSERT_NE(provisional, nullptr);
    ASSERT_EQ(provisional->raw.size(), 1u);
    EXPECT_EQ(provisional->raw[0].matchGuid, matchGuid);
    EXPECT_EQ(provisional->raw[0].mmr, 1209);
    EXPECT_FALSE(provisional->raw[0].trackerCovered);

    ranks.Reply(matchGuid, 1211, 51);
    const auto current = state.liveMatch->GetSnapshot()->sessionGraph;
    const auto* confirmed = current->FindPlaylist("2v2");
    ASSERT_NE(confirmed, nullptr);
    ASSERT_EQ(confirmed->raw.size(), 1u);
    EXPECT_EQ(confirmed->raw[0].matchGuid, matchGuid);
    EXPECT_EQ(confirmed->raw[0].mmr, 1211);
    EXPECT_TRUE(confirmed->raw[0].trackerCovered);
    EXPECT_EQ(provisional->raw[0].mmr, 1209);
}

TEST(MmrReconcilerTest, DestroyedMatchLossConfirmedByRatingDecrease) {
    MmrReconciler reconciler;

    PendingDestroyedMatchMmrRefresh pending;
    pending.matchGuid = "dest-loss-guid";
    pending.primaryId = "Steam|123";
    pending.name = "Ace";
    pending.playlist = "2v2";
    pending.previousMmr = 1200;
    pending.previousMatches = 50;
    pending.previousMmrIsPlaylistSpecific = true;
    pending.score = {1, 3};
    pending.localTeam = 0;
    pending.counterScope = {"Tracker", 11};
    pending.previousRankAtMs = 1;
    pending.destroyedAtUnixMs = 1;

    reconciler.EnqueuePendingDestroyedMatch(pending, 1);
    reconciler.SetCapture(pending.matchGuid, MatchRatingCapture{"generation", 1});
    EXPECT_TRUE(reconciler.HasPendingDestroyedMatch("dest-loss-guid"));

    const auto req = MakeRequest("dest-loss-guid", "2v2", 1200, 50, false);
    auto recResult = reconciler.ReconcileTrackerResponse(req, 1191, 51, {}, 1, "Steam|123", false, false);

    EXPECT_TRUE(recResult.applied);
    ASSERT_EQ(recResult.confirmations.size(), 1u);
    EXPECT_EQ(recResult.confirmations[0].matchGuid, "dest-loss-guid");
    EXPECT_FALSE(recResult.confirmations[0].won);
    ASSERT_EQ(recResult.span.size(), 1u);
    EXPECT_EQ(recResult.span[0].confirmedWin, false);
    EXPECT_EQ(recResult.span[0].attribution.post.mmr, 1191);
    EXPECT_FALSE(reconciler.HasPendingDestroyedMatch("dest-loss-guid"));
}

TEST(MmrReconcilerTest, DestroyedMatchWinConfirmedByRatingIncrease) {
    MmrReconciler reconciler;

    PendingDestroyedMatchMmrRefresh pending;
    pending.matchGuid = "dest-win-guid";
    pending.primaryId = "Steam|123";
    pending.name = "Ace";
    pending.playlist = "2v2";
    pending.previousMmr = 1200;
    pending.previousMatches = 50;
    pending.previousMmrIsPlaylistSpecific = true;
    pending.counterScope = {"Tracker", 11};
    pending.previousRankAtMs = 1;
    pending.destroyedAtUnixMs = 1;

    reconciler.EnqueuePendingDestroyedMatch(pending, 1);
    EXPECT_TRUE(reconciler.HasPendingDestroyedMatch("dest-win-guid"));

    const auto req = MakeRequest("dest-win-guid", "2v2", 1200, 50, true);
    auto recResult = reconciler.ReconcileTrackerResponse(req, 1209, 51, {}, 1, "Steam|123", false, false);

    EXPECT_TRUE(recResult.applied);
    ASSERT_EQ(recResult.confirmations.size(), 1u);
    EXPECT_EQ(recResult.confirmations[0].matchGuid, "dest-win-guid");
    EXPECT_TRUE(recResult.confirmations[0].won);
    EXPECT_FALSE(reconciler.HasPendingDestroyedMatch("dest-win-guid"));
}

TEST(MmrReconcilerTest, CumulativeCatchUpReplacesMultipleProvisionalPoints) {
    MmrReconciler reconciler;
    reconciler.EnqueuePostMatch("Steam|123", "match-1", "2v2", 1200, 50, true, true, 1);
    reconciler.EnqueuePostMatch("Steam|123", "match-2", "2v2", 1209, 50, true, true, 1);
    reconciler.SetCapture("match-1", MatchRatingCapture{"generation", 1});
    reconciler.SetCapture("match-2", MatchRatingCapture{"generation", 2});

    const auto req1 = MakeRequest("match-1", "2v2", 1200, 50, true);
    const auto req2 = MakeRequest("match-2", "2v2", 1209, 50, true);

    auto prov1 = reconciler.EnsureProvisionalPoint(req1, 1200, 1200, {}, 1200);
    EXPECT_TRUE(prov1.applied);
    ASSERT_TRUE(prov1.attribution);
    EXPECT_EQ(prov1.attribution->post.mmr, 1209);

    const float first[] = {1209.0f};
    auto prov2 = reconciler.EnsureProvisionalPoint(req2, 1209, 1200, first, 1200);
    EXPECT_TRUE(prov2.applied);
    ASSERT_TRUE(prov2.attribution);
    EXPECT_EQ(prov2.attribution->post.mmr, 1218);

    // Cumulative Tracker update: matches played jumped from 50 to 52, covering both matches
    const float tail[] = {1209.0f, 1218.0f};
    const auto rating = [&](std::string_view guid) -> std::optional<GraphRating> {
        if (guid == req1.matchGuid) return GraphRating{*prov1.attribution->post.mmr, true};
        if (guid == req2.matchGuid) return GraphRating{*prov2.attribution->post.mmr, true};
        return std::nullopt;
    };
    auto recResult = reconciler.ReconcileTrackerResponse(req2, 1220, 52, tail, 1, "Steam|123", false, false, rating);
    EXPECT_TRUE(recResult.applied);
    EXPECT_TRUE(recResult.allPendingCovered);
    ASSERT_EQ(recResult.updates.size(), 2u);

    // Match 1 was intermediate: estimated
    EXPECT_EQ(recResult.updates[0].matchGuid, "match-1");
    EXPECT_EQ(recResult.updates[0].attribution.coverage, RatingCoverage::Covered);
    EXPECT_FALSE(recResult.updates[0].attribution.post.evidence);
    EXPECT_EQ(recResult.updates[0].attribution.post.state, RatingSideState::Estimated);

    // Match 2 was latest: confirmed with exact Tracker rating
    EXPECT_EQ(recResult.updates[1].matchGuid, "match-2");
    const auto& post = recResult.updates[1].attribution.post;
    EXPECT_EQ(post.mmr, 1220);
    ASSERT_TRUE(post.evidence);
    EXPECT_EQ(post.evidence->count, 52);
    EXPECT_EQ(post.state, RatingSideState::Observed);

    ASSERT_EQ(recResult.span.size(), 2u);
    EXPECT_EQ(recResult.span[0].matchGuid, "match-1");
    EXPECT_EQ(recResult.span[1].matchGuid, "match-2");
    EXPECT_EQ(recResult.span[1].attribution.post.mmr, 1220);
}

TEST(MmrReconcilerTest, PendingLossUsesOnlyThePreviousEstimateFromTheSameCounter) {
    for (const bool sameCounter : {true, false}) {
        SCOPED_TRACE(sameCounter);
        MmrReconciler reconciler;
        reconciler.EnqueuePostMatch("Steam|123", "first", "2v2", 1222, 71, true, false, 1);
        const auto first = reconciler.EnsureProvisionalPoint(MakeRequest("first"), 1222, 1222, {}, 1222);
        ASSERT_TRUE(first.attribution);
        ASSERT_EQ(first.attribution->post.mmr, 1213);

        const int count = sameCounter ? 71 : 72;
        reconciler.EnqueuePostMatch("Steam|123", "second", "2v2", 1222, count, true, false, 1);
        reconciler.SetCapture("second", MatchRatingCapture{"generation", 2});
        const float tail[]{1213.0f};
        const auto second = reconciler.EnsureProvisionalPoint(MakeRequest("second"), 1222, 1222, tail, 1222);
        ASSERT_TRUE(second.pendingWrite);
        const auto& row = second.pendingWrite->attribution;
        EXPECT_EQ(row.pre.state, RatingSideState::Estimated);
        EXPECT_EQ(row.pre.mmr, sameCounter ? 1213 : 1222);
        ASSERT_TRUE(row.pre.evidence);
        EXPECT_EQ(row.pre.evidence->count, count);
        if (sameCounter) {
            EXPECT_EQ(row.pre.evidence->rosterMmr, 1222);
            EXPECT_EQ(row.pre.evidence->rosterReceivedAtMs, 1);
        }
        const auto delta = MatchRatingDelta(row);
        ASSERT_TRUE(delta);
        EXPECT_EQ(delta->value, -9);
        EXPECT_TRUE(delta->estimated);
    }
}

TEST(MmrReconcilerTest, DestroyedMatchFollowsTheRatingWhenAhead) {
    MmrReconciler reconciler;

    PendingDestroyedMatchMmrRefresh pending;
    pending.matchGuid = "ambig-guid";
    pending.primaryId = "Steam|123";
    pending.name = "Ace";
    pending.playlist = "2v2";
    pending.previousMmr = 650;
    pending.previousMatches = 254;
    pending.previousMmrIsPlaylistSpecific = true;
    pending.localTeam = 1;
    pending.score = {2, 4}; // Team 1 scored 4 > 2 -> Win
    pending.counterScope = {"Tracker", 11};
    pending.previousRankAtMs = 1;
    pending.destroyedAtUnixMs = 1;

    reconciler.EnqueuePendingDestroyedMatch(pending, 1);
    const auto req = MakeRequest("ambig-guid", "2v2", 650, 254, false);
    auto recResult = reconciler.ReconcileTrackerResponse(req, 659, 255, {}, 1, "Steam|123", false, false);

    EXPECT_TRUE(recResult.applied);
    ASSERT_EQ(recResult.confirmations.size(), 1u);
    EXPECT_EQ(recResult.confirmations[0].matchGuid, "ambig-guid");
    EXPECT_TRUE(recResult.confirmations[0].won);
}

namespace {
    const RankCounterScope kDoubles{"ServerA", 11};

    void AddDestroyed(MmrReconciler& reconciler, const std::string& guid, int mmr, int count, int64_t preAt, int64_t endAt,
                      std::array<int, 2> score, bool finished = false) {
        reconciler.EnqueuePendingDestroyedMatch(
            {.primaryId = "Steam|123", .matchGuid = guid, .playlist = "2v2", .localTeam = 1, .score = score, .previousMmr = mmr, .previousMatches = count, .previousMmrIsPlaylistSpecific = true, .finishedBeforeExit = finished, .destroyedAtUnixMs = endAt, .validCompetitiveMatch = true, .counterScope = kDoubles, .previousRankAtMs = preAt},
            1);
        reconciler.SetCapture(guid, MatchRatingCapture{"session", endAt});
    }

    MmrReconciler::ReconcileResult ReplyDoubles(MmrReconciler& reconciler, const std::string& guid, int mmr, int count, int64_t at) {
        return reconciler.ReconcileTrackerResponse(MakeRequest(guid), mmr, count, {}, 1, "Steam|123", false, true, {}, kDoubles, at);
    }
}

TEST(MmrReconcilerTest, UnverifiedDoublesLossDoesNotGainEightFromAStaleGraph) {
    MmrReconciler reconciler;
    reconciler.EnqueuePostMatch("Steam|123", "loss", "2v2", 1170, -1, true, false, 1, {}, 0, 40);
    reconciler.SetCapture("loss", MatchRatingCapture{"session", 4});
    const std::array tail{1151.0f, 1160.0f, 1169.0f, 1178.0f, 1187.0f};
    const auto result = reconciler.EnsureProvisionalPoint(MakeRequest("loss"), 1170, 1179, tail, 1169);
    ASSERT_TRUE(result.pendingWrite);
    const auto& row = result.pendingWrite->attribution;
    EXPECT_EQ(row.pre.mmr, 1170);
    EXPECT_EQ(row.pre.state, RatingSideState::Estimated);
    EXPECT_FALSE(row.pre.evidence);
    EXPECT_FALSE(row.counterOriginJson);
    EXPECT_EQ(row.post.state, RatingSideState::Estimated);
    EXPECT_EQ(row.post.mmr, 1161);
    const auto delta = MatchRatingDelta(row);
    ASSERT_TRUE(delta);
    EXPECT_EQ(delta->value, -9);
    EXPECT_TRUE(delta->estimated);
}

TEST(MmrReconcilerTest, EstablishedRankedEstimateLearnsOnlyTypicalSingleGameSteps) {
    struct Case {
        const char* playlist;
        int count;
        int step;
    };
    // The visible history includes several jumps across missing matches and one normal step.
    const std::array tail{1089.0f, 1103.0f, 1117.0f, 1132.0f, 1149.0f, 1167.0f, 1178.0f};
    for (const auto& [playlist, count, step] : {Case{"2v2", 107, 11}, Case{"2v2", 3, 14},
                                                Case{"2v2", -1, 11}, Case{"casual", 107, 14}}) {
        SCOPED_TRACE(playlist);
        SCOPED_TRACE(count);
        MmrReconciler reconciler;
        reconciler.EnqueuePostMatch("Steam|123", "win", playlist, 1160, count, true, true, 1, TrackerScope(playlist));
        const auto win = reconciler.EnsureProvisionalPoint(MakeRequest("win", playlist), 1160, 1160, tail, 1089);
        ASSERT_TRUE(win.attribution);
        const auto delta = MatchRatingDelta(*win.attribution);
        ASSERT_TRUE(delta);
        EXPECT_TRUE(delta->estimated);
        EXPECT_EQ(delta->value, step);
    }
}

TEST(MmrReconcilerTest, ACombinedRatingWaitsForBothResultsAndSplitsAtTheRealOpening) {
    for (const bool won : {true, false}) {
        SCOPED_TRACE(won);
        const int sign = won ? 1 : -1;
        MmrReconciler reconciler;
        reconciler.EnqueuePostMatch("Steam|123", "first", "2v2", 1160, 112, true, won, 1, kDoubles, 1, 10);
        reconciler.EnqueuePostMatch("Steam|123", "second", "2v2", 1160, 112, true, won, 1, kDoubles, 11, 20);
        EXPECT_TRUE(ReplyDoubles(reconciler, "first", 1160 + sign * 18, 113, 30).updates.empty());
        const auto reply = ReplyDoubles(reconciler, "second", 1160 + sign * 19, 114, 40);
        ASSERT_EQ(reply.updates.size(), 2u);
        int before = 1160;
        for (const auto& update : reply.updates) {
            const auto& row = update.attribution;
            EXPECT_EQ(row.pre.mmr, before);
            const auto delta = MatchRatingDelta(row);
            ASSERT_TRUE(delta);
            EXPECT_TRUE(delta->estimated);
            EXPECT_GE(delta->value * sign, 9);
            EXPECT_LE(delta->value * sign, 11);
            before = *row.post.mmr;
        }
        EXPECT_EQ(before, 1160 + sign * 19);
        EXPECT_EQ(reply.updates.back().attribution.post.state, RatingSideState::Observed);
    }
}

TEST(MmrReconcilerTest, OpeningWithBothWinsAlreadyIncludedDoesNotStealTheSecondWin) {
    MmrReconciler reconciler;
    reconciler.EnqueuePostMatch("Steam|123", "first", "2v2", 1160, 112, true, true, 1, kDoubles, 1, 10);
    reconciler.EnqueuePostMatch("Steam|123", "second", "2v2", 1178, 113, true, true, 1, kDoubles, 11, 20);
    const auto reply = ReplyDoubles(reconciler, "second", 1179, 114, 30);
    ASSERT_EQ(reply.updates.size(), 2u);
    EXPECT_EQ(reply.updates.front().attribution.post.state, RatingSideState::Estimated);
    EXPECT_EQ(reply.updates.front().attribution.post.mmr, 1169);
    EXPECT_EQ(reply.updates.back().attribution.pre.mmr, 1169);
    EXPECT_EQ(reply.updates.back().attribution.post.mmr, 1179);
}

TEST(MmrReconcilerTest, ConfirmedSingleLossWaitsForTheRatingToCatchUpToTheCount) {
    MmrReconciler reconciler;
    reconciler.EnqueuePostMatch("Steam|123", "loss", "2v2", 1179, 114, true, false, 1, kDoubles, 1, 10);
    EXPECT_TRUE(ReplyDoubles(reconciler, "loss", 1187, 115, 20).updates.empty());
    const auto reply = ReplyDoubles(reconciler, "loss", 1170, 115, 30);
    ASSERT_EQ(reply.updates.size(), 1u);
    const auto delta = MatchRatingDelta(reply.updates.front().attribution);
    ASSERT_TRUE(delta);
    EXPECT_FALSE(delta->estimated);
    EXPECT_EQ(delta->value, -9);
}

TEST(MmrReconcilerTest, EstablishedRankedLossUsesDefaultWhenAllStepsAreAtypical) {
    MmrReconciler reconciler;
    reconciler.EnqueuePostMatch("Steam|123", "loss", "2v2", 1179, 113, true, false, 1, kDoubles);
    const std::array tail{1187.0f, 1193.0f, 1199.0f, 1203.0f, 1220.0f, 1238.0f};
    const auto loss = reconciler.EnsureProvisionalPoint(MakeRequest("loss"), 1179, 1179, tail, 1187);
    ASSERT_TRUE(loss.attribution);
    EXPECT_EQ(loss.attribution->pre.mmr, 1179);
    EXPECT_EQ(loss.attribution->post.mmr, 1170);
}

TEST(MmrReconcilerTest, HiddenTieOrLeadCannotChainTwoMatchingRosterSamples) {
    for (const int localGoals : {1, 2}) {
        SCOPED_TRACE(localGoals);
        MmrReconciler reconciler;
        reconciler.EnqueuePostMatch("Steam|123", "win", "2v2", 1160, 50, true, true, 1, kDoubles, 1, 10);
        const auto win = reconciler.EnsureProvisionalPoint(MakeRequest("win"), 1160, 1160, {}, 1160);
        ASSERT_TRUE(win.attribution);
        ASSERT_EQ(win.attribution->post.mmr, 1169);
        const std::array tail{1169.0f};
        AddDestroyed(reconciler, "unknown", 1160, 50, 11, 20, {1, localGoals});
        const auto hidden = reconciler.EnsureProvisionalPoint(MakeRequest("unknown"), 1160, 1160, tail, 1160);
        EXPECT_EQ(hidden.unresolvedMmr, 1160);
        EXPECT_FALSE(hidden.pendingWrite);
        const auto* pending = reconciler.GetRecord("unknown");
        ASSERT_NE(pending, nullptr);
        EXPECT_FALSE(pending->resultKnown);
        EXPECT_FALSE(MatchRatingDelta(pending->attribution));

        reconciler.EnqueuePostMatch("Steam|123", "next", "2v2", 1160, 50, true, true, 1, kDoubles, 21, 30);
        const auto next = reconciler.EnsureProvisionalPoint(MakeRequest("next"), 1160, 1160, tail, 1160);
        ASSERT_TRUE(next.attribution);
        EXPECT_EQ(next.attribution->pre.mmr, 1160);
        EXPECT_EQ(next.attribution->post.mmr, 1169);
    }
}

TEST(MmrReconcilerTest, MatchingNumbersFromAnotherCounterScopeCannotChainEstimates) {
    for (const RankCounterScope& scope : {RankCounterScope{"Tracker", 11}, RankCounterScope{"ServerA", 12}}) {
        MmrReconciler reconciler;
        reconciler.EnqueuePostMatch("Steam|123", "first", "2v2", 1170, 50, true, true, 1, kDoubles, 1, 10);
        const auto first = reconciler.EnsureProvisionalPoint(MakeRequest("first"), 1170, 1170, {}, 1170);
        ASSERT_TRUE(first.attribution);
        ASSERT_EQ(first.attribution->post.mmr, 1179);
        reconciler.EnqueuePostMatch("Steam|123", "loss", "2v2", 1170, 50, true, false, 1, scope, 11, 20);
        const auto loss = reconciler.EnsureProvisionalPoint(MakeRequest("loss"), 1170, 1170, std::array{1179.0f}, 1170);
        ASSERT_TRUE(loss.attribution);
        EXPECT_EQ(loss.attribution->pre.mmr, 1170);
        EXPECT_EQ(loss.attribution->post.mmr, 1161);
    }
}

TEST(MmrReconcilerTest, DelayedObservationRebasesAnExistingEstimateWithoutChangingTheObservedSide) {
    MmrReconciler reconciler;
    reconciler.EnqueuePostMatch("Steam|123", "win", "2v2", 1170, 50, true, true, 1, kDoubles, 1, 10);
    reconciler.EnqueuePostMatch("Steam|123", "loss", "2v2", 1170, 50, true, false, 1, kDoubles, 11, 20);
    reconciler.SetCapture("loss", MatchRatingCapture{"session", 2});
    const auto loss = reconciler.EnsureProvisionalPoint(MakeRequest("loss"), 1170, 1170, {}, 1170);
    ASSERT_TRUE(loss.pendingWrite);
    ASSERT_EQ(loss.pendingWrite->attribution.post.mmr, 1161);

    const auto reply = ReplyDoubles(reconciler, "win", 1181, 51, 30);
    ASSERT_EQ(reply.updates.size(), 1u);
    ASSERT_EQ(reply.span.size(), 1u);
    const auto& reopened = reply.span.front().attribution;
    EXPECT_EQ(reopened.pre, reply.updates.front().attribution.post);
    EXPECT_EQ(reopened.pre.state, RatingSideState::Observed);
    EXPECT_EQ(reopened.post.state, RatingSideState::Estimated);
    EXPECT_EQ(reopened.post.mmr, 1172);
    const auto retried = reconciler.EnsureProvisionalPoint(MakeRequest("loss"), 1170, 1170, std::array{1198.0f}, 1170);
    ASSERT_TRUE(retried.pendingWrite);
    EXPECT_EQ(retried.pendingWrite->attribution, reopened);
}

TEST(MmrReconcilerTest, LargeDropAcrossATiedAndALostMatchSettlesBothAsLosses) {
    MmrReconciler reconciler;
    AddDestroyed(reconciler, "behind", 958, 9, 1, 10, {2, 0});
    AddDestroyed(reconciler, "tied", 958, 9, 11, 20, {1, 1});

    const auto reply = ReplyDoubles(reconciler, "tied", 932, 11, 30);
    ASSERT_EQ(reply.confirmations.size(), 2u);
    EXPECT_FALSE(reply.confirmations[0].won);
    EXPECT_FALSE(reply.confirmations[1].won);
    EXPECT_EQ(reconciler.PendingPlaylistCount("Steam|123", "2v2"), 0u);
}

TEST(MmrReconcilerTest, LaterOpeningRatingsSettleABacklogOfDestroyedMatches) {
    MmrReconciler reconciler;
    AddDestroyed(reconciler, "2052", 958, 9, 1, 10, {2, 0});
    AddDestroyed(reconciler, "2053", 958, 9, 11, 20, {1, 1});
    AddDestroyed(reconciler, "2054", 932, 11, 21, 30, {0, 2});
    AddDestroyed(reconciler, "2055", 920, 12, 31, 40, {0, 3});
    AddDestroyed(reconciler, "2056", 907, 13, 41, 50, {0, 2});
    AddDestroyed(reconciler, "2057", 895, 14, 51, 60, {2, 2});
    AddDestroyed(reconciler, "2058", 895, 14, 61, 70, {2, 0});
    const auto win = [&](const std::string& guid, int mmr, int count, int64_t preAt, int64_t endAt) {
        reconciler.EnqueuePostMatch("Steam|123", guid, "2v2", mmr, count, true, true, 1, kDoubles, preAt, endAt);
        reconciler.SetCapture(guid, MatchRatingCapture{"session", endAt});
    };
    win("2059", 883, 15, 71, 80);
    win("2060", 883, 17, 81, 90);
    win("2061", 895, 18, 91, 100);
    AddDestroyed(reconciler, "2062", 906, 19, 101, 110, {2, 1});
    win("2063", 894, 20, 111, 120);

    const auto reply = ReplyDoubles(reconciler, "2063", 906, 21, 130);
    ASSERT_EQ(reply.updates.size(), 12u);
    ASSERT_EQ(reply.confirmations.size(), 8u);
    for (const auto& confirmation : reply.confirmations)
        EXPECT_FALSE(confirmation.won) << confirmation.matchGuid;
    const std::array<std::pair<size_t, int>, 9> observed{{{1, 932}, {2, 920}, {3, 907}, {4, 895}, {7, 883}, {8, 895}, {9, 906}, {10, 894}, {11, 906}}};
    for (const auto& [index, mmr] : observed) {
        const auto& post = reply.updates[index].attribution.post;
        EXPECT_EQ(post.state, RatingSideState::Observed) << reply.updates[index].matchGuid;
        EXPECT_EQ(post.mmr, mmr) << reply.updates[index].matchGuid;
    }
    EXPECT_EQ(reply.updates[0].attribution.post.state, RatingSideState::Estimated);
    EXPECT_EQ(reconciler.PendingPlaylistCount("Steam|123", "2v2"), 0u);
}

TEST(MmrReconcilerTest, UndecidableTiesCloseWithoutBlockingTheNextMatch) {
    MmrReconciler reconciler;
    AddDestroyed(reconciler, "tie-a", 1200, 50, 1, 10, {1, 1});
    AddDestroyed(reconciler, "tie-b", 1200, 50, 11, 20, {0, 0});
    const auto closed = ReplyDoubles(reconciler, "tie-b", 1201, 52, 30);
    EXPECT_TRUE(closed.confirmations.empty());
    ASSERT_EQ(closed.span.size(), 2u);
    for (const auto& write : closed.span) {
        EXPECT_EQ(write.attribution.coverage, RatingCoverage::ClosedGap);
        EXPECT_FALSE(write.outcome);
    }

    AddDestroyed(reconciler, "next", 1201, 52, 31, 40, {1, 1});
    const auto next = ReplyDoubles(reconciler, "next", 1192, 53, 50);
    ASSERT_EQ(next.confirmations.size(), 1u);
    EXPECT_EQ(next.confirmations.front().matchGuid, "next");
    EXPECT_FALSE(next.confirmations.front().won);
}

TEST(MmrReconcilerTest, LevelRatingSettlesALossAndAWinThatCancelOut) {
    for (const bool finished : {false, true}) {
        SCOPED_TRACE(finished);
        MmrReconciler reconciler;
        AddDestroyed(reconciler, "left", 1189, 87, 1, 10, {5, 4}, finished);
        reconciler.EnqueuePostMatch("Steam|123", "won", "2v2", 1189, 87, true, true, 1, kDoubles, 11, 20);
        EXPECT_TRUE(ReplyDoubles(reconciler, "won", 1189, 89, 30).span.empty());
        EXPECT_TRUE(ReplyDoubles(reconciler, "won", 1189, 89, 5029).span.empty());
        EXPECT_EQ(reconciler.PendingPlaylistCount("Steam|123", "2v2"), 2u);
        const auto reply = ReplyDoubles(reconciler, "won", 1189, 89, 5030);
        ASSERT_EQ(reply.confirmations.size(), 1u);
        EXPECT_EQ(reply.confirmations.front().matchGuid, "left");
        EXPECT_FALSE(reply.confirmations.front().won);
        ASSERT_EQ(reply.updates.size(), 2u);
        EXPECT_EQ(reply.updates[0].attribution.post.mmr, 1180);
        EXPECT_EQ(reply.updates[1].attribution.post.mmr, 1189);
        EXPECT_EQ(reconciler.PendingPlaylistCount("Steam|123", "2v2"), 0u);
    }
}

TEST(MmrReconcilerTest, LevelRatingWaitsForTheLongerOfCacheLifetimeAndSettleDelay) {
    for (const int64_t minimum : {1'000, 30'000}) {
        SCOPED_TRACE(minimum);
        MmrReconciler reconciler;
        AddDestroyed(reconciler, "left", 1189, 87, 1, 10, {5, 4});
        reconciler.EnqueuePostMatch("Steam|123", "won", "2v2", 1189, 87, true, true, 1, kDoubles, 11, 20);
        const auto reply = [&](int64_t at) {
            return reconciler.ReconcileTrackerResponse(MakeRequest("won"), 1189, 89, {}, 1, "Steam|123",
                                                       false, true, {}, kDoubles, at, true, true, minimum);
        };
        const int64_t ready = 30 + (minimum < 5'000 ? 5'000 : minimum);
        EXPECT_TRUE(reply(30).span.empty());
        EXPECT_TRUE(reply(ready - 1).span.empty());
        const auto settled = reply(ready);
        ASSERT_EQ(settled.confirmations.size(), 1u);
        EXPECT_FALSE(settled.confirmations.front().won);
        EXPECT_EQ(settled.updates.size(), 2u);
    }
}

TEST(MmrReconcilerTest, OlderOrRepeatedServerObservationCannotCorrectALevelRating) {
    MmrReconciler reconciler;
    AddDestroyed(reconciler, "left", 1200, 50, 1, 10, {2, 0});
    reconciler.EnqueuePostMatch("Steam|123", "won", "2v2", 1200, 50, true, true, 1, kDoubles, 11, 20);
    EXPECT_TRUE(ReplyDoubles(reconciler, "won", 1200, 52, 10'000).updates.empty());
    for (const auto at : {0, 9'999, 10'000}) {
        const auto delayed = ReplyDoubles(reconciler, "won", 1180, 51, at);
        EXPECT_TRUE(delayed.updates.empty());
        EXPECT_TRUE(delayed.confirmations.empty());
    }
    EXPECT_EQ(reconciler.PendingPlaylistCount("Steam|123", "2v2"), 2u);
    const auto corrected = ReplyDoubles(reconciler, "won", 1202, 52, 10'001);
    ASSERT_EQ(corrected.confirmations.size(), 1u);
    EXPECT_FALSE(corrected.confirmations.front().won);
    ASSERT_EQ(corrected.updates.size(), 2u);
    const auto& post = corrected.updates.back().attribution.post;
    EXPECT_EQ(post.mmr, 1202);
    ASSERT_TRUE(post.evidence);
    EXPECT_EQ(post.evidence->receivedAtMs, 10'001);
}

TEST(MmrReconcilerTest, RestoredOpeningRejectsAReplyOlderThanItsObservation) {
    MmrReconciler original;
    original.EnqueuePostMatch("Steam|123", "first", "2v2", 1200, 50, true, true, 1, kDoubles, 1, 10);
    AddDestroyed(original, "left", 1200, 50, 11, 20, {2, 1});
    ASSERT_EQ(ReplyDoubles(original, "first", 1209, 51, 30).updates.size(), 1u);
    const auto* saved = original.GetRecord("left");
    ASSERT_NE(saved, nullptr);
    MmrReconciler restored;
    restored.Restore({{*saved->capture, saved->matchGuid, saved->primaryId, saved->attribution}, "Hero", 20, {}, 1, {2, 1}});
    EXPECT_TRUE(ReplyDoubles(restored, "left", 1218, 52, 25).confirmations.empty());
    const auto corrected = ReplyDoubles(restored, "left", 1200, 52, 40);
    ASSERT_EQ(corrected.confirmations.size(), 1u);
    EXPECT_FALSE(corrected.confirmations.front().won);
}

TEST(MmrReconcilerTest, LevelRatingWaitsWhenTheResultsCannotCancelOut) {
    for (const std::optional<bool> second : {std::optional<bool>{}, std::optional{false}}) {
        SCOPED_TRACE(second.has_value());
        MmrReconciler reconciler;
        AddDestroyed(reconciler, "left", 1200, 50, 1, 10, {2, 0});
        if (second)
            reconciler.EnqueuePostMatch("Steam|123", "second", "2v2", 1200, 50, true, *second, 1, kDoubles, 11, 20);
        else
            AddDestroyed(reconciler, "second", 1200, 50, 11, 20, {3, 1});
        for (const int64_t at : {30, 60'030}) {
            const auto stale = ReplyDoubles(reconciler, "second", 1200, 52, at);
            EXPECT_TRUE(stale.confirmations.empty());
            EXPECT_TRUE(stale.span.empty());
        }
        EXPECT_EQ(reconciler.PendingPlaylistCount("Steam|123", "2v2"), 2u);

        const auto fresh = ReplyDoubles(reconciler, "second", 1182, 52, 60'031);
        ASSERT_EQ(fresh.confirmations.size(), second ? 1u : 2u);
        for (const auto& confirmation : fresh.confirmations)
            EXPECT_FALSE(confirmation.won) << confirmation.matchGuid;
    }
}

TEST(MmrReconcilerTest, OnlyAFinishedMatchKeepsItsScoreWhenTheRatingFitsBoth) {
    for (const bool finished : {false, true}) {
        SCOPED_TRACE(finished);
        MmrReconciler reconciler;
        AddDestroyed(reconciler, "ahead", 1200, 50, 1, 10, {2, 3}, finished);
        AddDestroyed(reconciler, "behind", 1200, 50, 11, 20, {3, 0});
        const auto reply = ReplyDoubles(reconciler, "behind", 1193, 52, 30);
        ASSERT_EQ(reply.confirmations.size(), 2u);
        EXPECT_EQ(reply.confirmations[0].won, finished);
        EXPECT_FALSE(reply.confirmations[1].won);
    }
}

TEST(MmrReconcilerTest, FinishedFlagSurvivesARestart) {
    MmrReconciler reconciler;
    AddDestroyed(reconciler, "ahead", 1200, 50, 1, 10, {2, 3}, true);
    const auto* saved = reconciler.GetRecord("ahead");
    ASSERT_NE(saved, nullptr);
    ASSERT_TRUE(saved->attribution.pendingOutcomeJson);
    EXPECT_NE(saved->attribution.pendingOutcomeJson->find(R"("finished":true)"), std::string::npos);

    MmrReconciler restarted;
    restarted.Restore({{*saved->capture, saved->matchGuid, saved->primaryId, saved->attribution}, "Hero", 10, {}, 1, {2, 3}, false, true});
    AddDestroyed(restarted, "behind", 1200, 50, 11, 20, {3, 0});
    const auto reply = ReplyDoubles(restarted, "behind", 1193, 52, 30);
    ASSERT_EQ(reply.confirmations.size(), 2u);
    EXPECT_TRUE(reply.confirmations[0].won);
}

TEST(MmrReconcilerTest, UnrecordedGamesSettleAPendingMatchOnlyWhenTheRatingIsClear) {
    struct Case {
        int mmr;
        std::optional<bool> won;
    };
    for (const auto& [mmr, won] : {Case{1174, false}, Case{1226, true}, Case{1188, std::nullopt}, Case{1201, std::nullopt}}) {
        SCOPED_TRACE(mmr);
        MmrReconciler reconciler;
        AddDestroyed(reconciler, "left", 1200, 50, 1, 10, {0, 2});
        const auto reply = ReplyDoubles(reconciler, "left", mmr, 52, 30);
        ASSERT_EQ(reply.span.size(), 1u);
        EXPECT_EQ(reply.span.front().attribution.coverage, RatingCoverage::ClosedGap);
        EXPECT_FALSE(reply.span.front().attribution.post.mmr);
        EXPECT_EQ(reply.span.front().confirmedWin, won);
        ASSERT_EQ(reply.confirmations.size(), won ? 1u : 0u);
        if (won) EXPECT_EQ(reply.confirmations.front().won, *won);
        EXPECT_EQ(reconciler.PendingPlaylistCount("Steam|123", "2v2"), 0u);
    }
}

TEST(MmrReconcilerTest, NextOpeningRatingSettlesAMatchBeforeAnUnrecordedGame) {
    MmrReconciler reconciler;
    AddDestroyed(reconciler, "left", 1200, 50, 1, 10, {0, 2});
    AddDestroyed(reconciler, "next", 1190, 51, 11, 20, {1, 1});
    const auto reply = ReplyDoubles(reconciler, "next", 1191, 54, 30);
    ASSERT_EQ(reply.confirmations.size(), 1u);
    EXPECT_EQ(reply.confirmations.front().matchGuid, "left");
    EXPECT_FALSE(reply.confirmations.front().won);
    ASSERT_EQ(reply.span.size(), 2u) << "each match is written once";
    EXPECT_EQ(reply.span[0].attribution.coverage, RatingCoverage::Covered);
    EXPECT_EQ(reply.span[0].attribution.post.mmr, 1190);
    EXPECT_EQ(reply.span[1].matchGuid, "next");
    EXPECT_EQ(reply.span[1].attribution.coverage, RatingCoverage::ClosedGap);
    EXPECT_FALSE(reply.span[1].confirmedWin);
}

TEST(MmrReconcilerTest, GapBeforeALaterMatchUsesThatMatchsOpeningRating) {
    MmrReconciler reconciler;
    AddDestroyed(reconciler, "left", 1200, 50, 1, 10, {0, 2});
    AddDestroyed(reconciler, "after-gap", 1175, 52, 11, 20, {1, 1});
    const auto reply = ReplyDoubles(reconciler, "after-gap", 1186, 53, 30);
    ASSERT_EQ(reply.confirmations.size(), 1u);
    EXPECT_EQ(reply.confirmations.front().matchGuid, "left");
    EXPECT_FALSE(reply.confirmations.front().won);

    const auto next = ReplyDoubles(reconciler, "after-gap", 1186, 53, 31);
    ASSERT_EQ(next.confirmations.size(), 1u);
    EXPECT_EQ(next.confirmations.front().matchGuid, "after-gap");
    EXPECT_TRUE(next.confirmations.front().won);
}

TEST(MmrReconcilerTest, CounterRollbackResetsBaseline) {
    MmrReconciler reconciler;
    reconciler.EnqueuePostMatch("Steam|123", "match-old", "2v2", 1200, 100, true, true, 1);
    const auto reqOld = MakeRequest("match-old", "2v2", 1200, 100, true);
    auto resOld = reconciler.ReconcileTrackerResponse(reqOld, 1209, 101, {}, 1, "Steam|123", false, false);
    EXPECT_TRUE(resOld.applied);

    // New season starts with previousMatches = 0
    reconciler.EnqueuePostMatch("Steam|123", "match-new", "2v2", 1000, 0, true, true, 2);
    const auto reqNew = MakeRequest("match-new", "2v2", 1000, 0, true, "Steam|123", 2);
    auto resNew = reconciler.ReconcileTrackerResponse(reqNew, 1009, 1, {}, 2, "Steam|123", false, false);
    EXPECT_TRUE(resNew.applied);
    ASSERT_EQ(resNew.updates.size(), 1u);
    EXPECT_EQ(resNew.updates[0].matchGuid, "match-new");
    ASSERT_TRUE(resNew.updates[0].attribution.post.evidence);
    EXPECT_EQ(resNew.updates[0].attribution.post.evidence->count, 1);
}

TEST(MmrReconcilerTest, CountDropClosesOldWorkWithoutJoiningTheNextSegment) {
    using namespace database::repository;
    MmrReconciler reconciler;
    reconciler.EnqueuePostMatch("Steam|123", "old", "2v2", 1200, 50, true, true, 1, {"Tracker", 11}, 1, 2);
    reconciler.SetCapture("old", MatchRatingCapture{"session", 1});
    reconciler.EnqueuePostMatch("Steam|123", "new", "2v2", 900, 3, true, true, 1, {"Tracker", 11}, 3, 4);
    reconciler.SetCapture("new", MatchRatingCapture{"session", 2});

    const auto reply = reconciler.ReconcileTrackerResponse(MakeRequest("new"), 909, 4, {}, 1,
                                                           "Steam|123", false, true, {}, {"Tracker", 11}, 5);
    ASSERT_EQ(reply.span.size(), 2u);
    EXPECT_EQ(reply.span[0].matchGuid, "old");
    EXPECT_EQ(reply.span[0].attribution.coverage, RatingCoverage::ClosedGap);
    EXPECT_EQ(reply.span[0].attribution.post.state, RatingSideState::Pending);
    EXPECT_EQ(reply.span[1].matchGuid, "new");
    EXPECT_EQ(reply.span[1].attribution.coverage, RatingCoverage::Covered);
    EXPECT_EQ(reply.span[1].attribution.pre.mmr, 900);
    EXPECT_EQ(reply.span[1].attribution.post.mmr, 909);
    EXPECT_NE(reply.span[0].attribution.segment, reply.span[1].attribution.segment);
}

TEST(MmrReconcilerTest, AnotherScopeCannotResolveAnOpenCounterButCanStartItsOwnSegment) {
    using namespace database::repository;
    MmrReconciler reconciler;
    reconciler.EnqueuePostMatch("Steam|123", "old", "2v2", 1200, 50, true, true, 1, {"Tracker", 11}, 1, 2);
    reconciler.SetCapture("old", MatchRatingCapture{"session", 1});
    EXPECT_TRUE(reconciler.ReconcileTrackerResponse(MakeRequest("old"), 1209, 51, {}, 1,
                                                    "Steam|123", false, true, {}, {"ServerA", 11}, 3)
                    .span.empty());

    reconciler.EnqueuePostMatch("Steam|123", "new", "2v2", 1310, 99, true, true, 1, {"ServerA", 11}, 4, 5);
    reconciler.SetCapture("new", MatchRatingCapture{"session", 2});
    const auto reply = reconciler.ReconcileTrackerResponse(MakeRequest("new"), 1319, 100, {}, 1,
                                                           "Steam|123", false, true, {}, {"ServerA", 11}, 6);
    ASSERT_EQ(reply.span.size(), 2u);
    EXPECT_EQ(reply.span[0].attribution.coverage, RatingCoverage::ClosedGap);
    EXPECT_EQ(reply.span[1].attribution.post.evidence->source, "ServerA");
    EXPECT_EQ(reply.span[1].attribution.post.mmr, 1319);
}

TEST(MmrReconcilerTest, VoidedDestroyedMatchDoesNotConsumeNextObservedBoundary) {
    MmrReconciler reconciler;
    PendingDestroyedMatchMmrRefresh pending{
        .primaryId = "Steam|123", .matchGuid = "void", .playlist = "2v2", .previousMmr = 1200, .previousMatches = 50, .previousMmrIsPlaylistSpecific = true, .destroyedAtUnixMs = 2, .counterScope = {"Tracker", 11}, .previousRankAtMs = 1};
    reconciler.EnqueuePendingDestroyedMatch(pending, 1);
    reconciler.SetCapture("void", MatchRatingCapture{"session", 1});
    reconciler.EnqueuePostMatch("Steam|123", "kept", "2v2", 1200, 50, true, true, 1, {"Tracker", 11}, 3, 4);
    reconciler.SetCapture("kept", MatchRatingCapture{"session", 2});
    reconciler.VoidPendingDestroyedMatch("void");
    const auto reply = reconciler.ReconcileTrackerResponse(MakeRequest("kept"), 1209, 51, {}, 1,
                                                           "Steam|123", false, true, {}, {"Tracker", 11}, 5);
    ASSERT_EQ(reply.span.size(), 1u);
    EXPECT_EQ(reply.span[0].matchGuid, "kept");
    EXPECT_EQ(reply.span[0].attribution.post.mmr, 1209);
    EXPECT_TRUE(reply.confirmations.empty());
}

TEST(MmrReconcilerTest, MoreProviderMatchesThanLocalGamesClosesTheGapWithoutAPost) {
    MmrReconciler reconciler;
    reconciler.EnqueuePostMatch("Steam|123", "old", "2v2", 1200, 50, true, true, 1, {"Tracker", 11}, 1, 2);
    reconciler.SetCapture("old", MatchRatingCapture{"session", 1});
    const auto jump = reconciler.ReconcileTrackerResponse(MakeRequest("old"), 1227, 53, {}, 1,
                                                          "Steam|123", false, true, {}, {"Tracker", 11}, 3);
    ASSERT_EQ(jump.span.size(), 1u);
    EXPECT_EQ(jump.span.front().attribution.coverage, database::repository::RatingCoverage::ClosedGap);
    EXPECT_FALSE(jump.span.front().attribution.post.mmr);
    reconciler.EnqueuePostMatch("Steam|123", "next", "2v2", 1227, 53, true, false, 1, {"Tracker", 11}, 4, 5);
    reconciler.SetCapture("next", MatchRatingCapture{"session", 2});
    const auto fresh = reconciler.ReconcileTrackerResponse(MakeRequest("next"), 1218, 54, {}, 1,
                                                           "Steam|123", false, true, {}, {"Tracker", 11}, 6);
    ASSERT_EQ(fresh.span.size(), 1u);
    EXPECT_NE(fresh.span.front().attribution.segment, jump.span.front().attribution.segment);
    EXPECT_EQ(fresh.span.front().attribution.pre.mmr, 1227);
    EXPECT_EQ(fresh.span.front().attribution.post.mmr, 1218);
}

TEST(MmrReconcilerTest, ObservedOpeningForPendingFollowerSurvivesRestart) {
    using namespace database::repository;
    for (const bool queuedBefore : {false, true}) {
        SCOPED_TRACE(queuedBefore);
        MmrReconciler reconciler;
        reconciler.EnqueuePostMatch("Steam|123", "first", "2v2", 1200, 50, true, true, 1, {"Tracker", 11}, 1, 2);
        reconciler.SetCapture("first", MatchRatingCapture{"session", 1});
        const auto enqueueFollower = [&] {
            reconciler.EnqueuePostMatch("Steam|123", "next", "2v2", 0, -1, false, true, 1, {}, 0, 4);
            reconciler.SetCapture("next", MatchRatingCapture{"session", 2});
        };
        if (queuedBefore) enqueueFollower();
        const auto first = reconciler.ReconcileTrackerResponse(MakeRequest("first"), 1211, 51, {}, 1,
                                                               "Steam|123", false, true, {}, {"Tracker", 11}, 5);
        ASSERT_EQ(first.span.size(), queuedBefore ? 2u : 1u);
        if (!queuedBefore) enqueueFollower();
        const auto* open = reconciler.GetRecord("next");
        ASSERT_NE(open, nullptr);
        EXPECT_EQ(open->attribution.pre.state, RatingSideState::Observed);
        EXPECT_EQ(open->attribution.pre.mmr, 1211);

        MmrReconciler restarted;
        restarted.Restore({{*open->capture, open->matchGuid, open->primaryId, open->attribution}, "Hero", 4, true, 0});
        const auto confirmed = restarted.ReconcileTrackerResponse(MakeRequest("next"), 1220, 52, {}, 1,
                                                                  "Steam|123", false, true, {}, {"Tracker", 11}, 6);
        ASSERT_EQ(confirmed.span.size(), 1u);
        EXPECT_EQ(confirmed.span.front().attribution.pre, first.span.front().attribution.post);
        EXPECT_EQ(confirmed.span.front().attribution.ordinal, 2);
        EXPECT_EQ(confirmed.span.front().attribution.post.mmr, 1220);
    }
}

TEST(MmrReconcilerTest, StaleServerATournamentPreDoesNotResetPublishedCount) {
    MmrReconciler reconciler;
    const std::string account = "Epic|fixture|0";
    const RankCounterScope scope{"ServerA", 34};
    const auto finish = [&](const char* guid, int order, int mmr, int count, int64_t preAt, int64_t endAt) {
        reconciler.EnqueuePostMatch(account, guid, "t", mmr, count, true, true, 1, scope, preAt, endAt);
        reconciler.SetCapture(guid, MatchRatingCapture{"session", order});
        return MakeRequest(guid, "t", mmr, count, true, account);
    };
    const auto reply = [&](const MMRRequest& request, int mmr, int count, int64_t receivedAt) {
        return reconciler.ReconcileTrackerResponse(request, mmr, count, {}, 1, account,
                                                   false, true, {}, scope, receivedAt);
    };
    const auto first = finish("1915", 1, 1125, 5, 1796686400000, 1796686566581);
    const auto opening = reply(first, 1147, 6, 1796687119084);
    ASSERT_EQ(opening.updates.size(), 1u);
    EXPECT_EQ(opening.updates.front().attribution.post.state, RatingSideState::Observed);
    ASSERT_TRUE(opening.updates.front().attribution.post.evidence);
    EXPECT_EQ(opening.updates.front().attribution.post.evidence->receivedAtMs, 1796687119084);

    const auto delayed = finish("1916", 2, 1147, 6, 1796687119084, 1796687116254);
    EXPECT_FALSE(reply(delayed, 1147, 6, 1796687122000).applied);
    const auto middle = finish("1917", 3, 1147, 6, 1796687119084, 1796687831000);
    auto estimate = reconciler.EnsureProvisionalPoint(middle, 1147, 1147, {}, 1147);
    ASSERT_TRUE(estimate.applied);
    EXPECT_FALSE(reply(middle, 1147, 6, 1796687841206).applied);
    const auto latest = finish("1918", 4, 1147, 6, 1796687841206, 1796688310186);

    const auto late = reply(delayed, 1169, 7, 1796688313162);
    ASSERT_EQ(late.updates.size(), 1u);
    EXPECT_EQ(late.updates.front().matchGuid, "1916");
    const auto& facts = late.updates.front().attribution;
    EXPECT_EQ(facts.post.state, RatingSideState::Observed);
    EXPECT_EQ(facts.post.mmr, 1169);
    ASSERT_TRUE(facts.pre.evidence);
    ASSERT_TRUE(facts.post.evidence);
    EXPECT_EQ(facts.pre.evidence->count, 6);
    EXPECT_EQ(facts.post.evidence->effectiveToMs, 1796687116254);
    EXPECT_EQ(facts.post.evidence->count, 7);

    const auto repeated = reply(latest, 1169, 7, 1796688316652);
    EXPECT_TRUE(repeated.span.empty());
    const auto* pendingMiddle = reconciler.GetRecord("1917");
    ASSERT_NE(pendingMiddle, nullptr);
    EXPECT_EQ(pendingMiddle->attribution.coverage, RatingCoverage::Open);
    EXPECT_EQ(pendingMiddle->attribution.pre, facts.post);
    EXPECT_EQ(pendingMiddle->attribution.post.state, RatingSideState::Estimated);
    ASSERT_NE(reconciler.GetRecord("1918"), nullptr);

    const auto next = reply(latest, 1188, 8, 1796688320000);
    ASSERT_EQ(next.updates.size(), 1u);
    EXPECT_EQ(next.updates.front().matchGuid, "1917");
    EXPECT_EQ(next.updates.front().attribution.pre, facts.post);
    EXPECT_EQ(next.updates.front().attribution.post.mmr, 1188);
    const auto* pendingLatest = reconciler.GetRecord("1918");
    ASSERT_NE(pendingLatest, nullptr);
    EXPECT_EQ(pendingLatest->attribution.pre, next.updates.front().attribution.post);

    const auto last = reply(latest, 1210, 9, 1796688323000);
    ASSERT_EQ(last.updates.size(), 1u);
    EXPECT_EQ(last.updates.front().matchGuid, "1918");
    EXPECT_EQ(last.updates.front().attribution.post.mmr, 1210);
}

TEST(MmrReconcilerTest, PublishedCountCannotCloseAnotherPostWithoutProvenRollback) {
    MmrReconciler reconciler;
    const RankCounterScope scope{"Tracker", 11};
    reconciler.EnqueuePostMatch("Steam|123", "first", "2v2", 1200, 50, true, true, 1, scope, 1, 2);
    const auto first = reconciler.ReconcileTrackerResponse(MakeRequest("first"), 1211, 51, {}, 1,
                                                           "Steam|123", false, true, {}, scope, 10);
    ASSERT_EQ(first.updates.size(), 1u);

    reconciler.EnqueuePostMatch("Steam|123", "later", "2v2", 1200, 50, true, true, 1, scope, 4, 8);
    const auto duplicate = reconciler.ReconcileTrackerResponse(MakeRequest("later"), 1211, 51, {}, 1,
                                                               "Steam|123", false, true, {}, scope, 10);
    EXPECT_TRUE(duplicate.updates.empty());
    const auto repeated = reconciler.ReconcileTrackerResponse(MakeRequest("later"), 1212, 51, {}, 1,
                                                              "Steam|123", false, true, {}, scope, 11);
    EXPECT_TRUE(repeated.updates.empty());
    EXPECT_NE(reconciler.GetRecord("later"), nullptr);
}

TEST(MmrReconcilerTest, FreshLowerPrePermitsReusingCountInNewEpoch) {
    for (const bool withOldPending : {false, true}) {
        SCOPED_TRACE(withOldPending);
        MmrReconciler reconciler;
        const RankCounterScope scope{"Tracker", 11};
        reconciler.EnqueuePostMatch("Steam|123", "first", "2v2", 1200, 50, true, true, 1, scope, 1, 2);
        const auto first = reconciler.ReconcileTrackerResponse(MakeRequest("first"), 1211, 51, {}, 1,
                                                               "Steam|123", false, true, {}, scope, 10);
        ASSERT_EQ(first.updates.size(), 1u);
        if (withOldPending) {
            reconciler.EnqueuePostMatch("Steam|123", "old", "2v2", 1211, 51, true, true, 1, scope, 11, 20);
            reconciler.SetCapture("old", MatchRatingCapture{"session", 2});
        }
        reconciler.EnqueuePostMatch("Steam|123", "new", "2v2", 900, 50, true, true, 1, scope, 21, 22);
        const auto reset = reconciler.ReconcileTrackerResponse(MakeRequest("new"), 912, 51, {}, 1,
                                                               "Steam|123", false, true, {}, scope, 25);
        ASSERT_EQ(reset.updates.size(), 1u);
        EXPECT_EQ(reset.updates.front().matchGuid, "new");
        EXPECT_EQ(reset.updates.front().attribution.post.state, RatingSideState::Observed);
        EXPECT_EQ(reset.updates.front().attribution.post.mmr, 912);
        if (withOldPending) {
            ASSERT_EQ(reset.span.size(), 1u);
            EXPECT_EQ(reset.span.front().matchGuid, "old");
            EXPECT_EQ(reset.span.front().attribution.coverage, RatingCoverage::ClosedGap);
        }
    }
}
