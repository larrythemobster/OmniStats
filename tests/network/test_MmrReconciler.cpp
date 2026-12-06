#include <gtest/gtest.h>
#include "network/mmr/MmrReconciler.hpp"
#include "core/state/LiveMatchStore.hpp"
#include <mutex>
#include <shared_mutex>
#include <thread>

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
    EXPECT_TRUE(staleResult.publication.updates.empty());

    // 2. Provisional point is generated while waiting for Tracker
    auto provResult = reconciler.EnsureProvisionalPoint(req, 1200, 1200, 50, {}, 1200);
    EXPECT_TRUE(provResult.applied);
    EXPECT_EQ(provResult.publication.matchGuid, matchGuid);
    EXPECT_EQ(provResult.publication.provisionalMmr, 1209);
    EXPECT_EQ(provResult.publication.matchesPlayed, 50);
    ASSERT_TRUE(provResult.pendingWrite);
    EXPECT_EQ(provResult.pendingWrite->matchGuid, matchGuid);
    EXPECT_EQ(provResult.pendingWrite->attribution.post.mmr, 1209);

    // 3. Second poll still lagged; provisional point is not duplicated
    auto stillLagged = reconciler.ReconcileTrackerResponse(req, 1200, 50, {}, 1, "Steam|123", false, false);
    EXPECT_FALSE(stillLagged.applied);

    // 4. Tracker lag resolves: matchesPlayed increments and confirmed MMR is published
    auto confirmedResult = reconciler.ReconcileTrackerResponse(req, 1211, 51, {1209.0f}, 1, "Steam|123", false, false);
    EXPECT_TRUE(confirmedResult.applied);
    EXPECT_TRUE(confirmedResult.allPendingCovered);
    ASSERT_EQ(confirmedResult.publication.updates.size(), 1u);
    EXPECT_EQ(confirmedResult.publication.updates[0].matchGuid, matchGuid);
    EXPECT_EQ(confirmedResult.publication.updates[0].mmr, 1211);
    EXPECT_EQ(confirmedResult.publication.updates[0].matchesPlayed, 51);
    EXPECT_FALSE(confirmedResult.publication.updates[0].valueEstimated);
    ASSERT_EQ(confirmedResult.span.size(), 1u);
    EXPECT_EQ(confirmedResult.span[0].matchGuid, matchGuid);
    EXPECT_EQ(confirmedResult.span[0].attribution.post.mmr, 1211);
}

TEST(MmrReconcilerTest, ConfirmedRatingReplacesTheProvisionalMatchPoint) {
    MatchState match;
    match.myPrimaryId = "Steam|123";
    match.sessionGeneration = 1;
    MmrReconciler reconciler;
    const std::string matchGuid = "provisional-match";
    const auto req = MakeRequest(matchGuid);
    reconciler.EnqueuePostMatch(req.primaryId, matchGuid, req.playlist, 1200, 50, true, true, 1);

    auto& history = match.mmrHistory;
    const auto provisional = reconciler.EnsureProvisionalPoint(req, 1200, 1200, 50, {}, 1200);
    ASSERT_TRUE(provisional.applied);
    MmrPublisher::PublishProvisionalPoint(match, provisional.publication);
    ASSERT_EQ(history.playlists["2v2"].matches.size(), 1u);
    EXPECT_EQ(history.playlists["2v2"].matches[0].mmr, 1209);
    EXPECT_FALSE(history.playlists["2v2"].matches[0].trackerCovered);

    const auto confirmed = reconciler.ReconcileTrackerResponse(
        req, 1211, 51, history.playlists["2v2"].samples, 1, req.primaryId, false, false,
        &history.playlists["2v2"].matches);
    ASSERT_TRUE(confirmed.applied);
    MmrPublisher::PublishReconciledPoints(match, confirmed.publication);
    ASSERT_EQ(history.playlists["2v2"].matches.size(), 1u);
    EXPECT_EQ(history.playlists["2v2"].matches[0].mmr, 1211);
    EXPECT_TRUE(history.playlists["2v2"].matches[0].trackerCovered);
    ASSERT_EQ(history.playlists["2v2"].samples.size(), 1u);
    EXPECT_FLOAT_EQ(history.playlists["2v2"].samples[0], 1211.0f);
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

    auto prov1 = reconciler.EnsureProvisionalPoint(req1, 1200, 1200, 50, {}, 1200);
    EXPECT_TRUE(prov1.applied);
    EXPECT_EQ(prov1.publication.provisionalMmr, 1209);

    auto prov2 = reconciler.EnsureProvisionalPoint(req2, 1209, 1200, 50, {1209.0f}, 1200);
    EXPECT_TRUE(prov2.applied);
    EXPECT_EQ(prov2.publication.provisionalMmr, 1218);

    // Cumulative Tracker update: matches played jumped from 50 to 52, covering both matches
    auto recResult = reconciler.ReconcileTrackerResponse(req2, 1220, 52, {1209.0f, 1218.0f}, 1, "Steam|123", false, false);
    EXPECT_TRUE(recResult.applied);
    EXPECT_TRUE(recResult.allPendingCovered);
    ASSERT_EQ(recResult.publication.updates.size(), 2u);

    // Match 1 was intermediate: estimated
    EXPECT_EQ(recResult.publication.updates[0].matchGuid, "match-1");
    EXPECT_EQ(recResult.publication.updates[0].matchesPlayed, -1);
    EXPECT_FALSE(recResult.publication.updates[0].attribution.post.evidence);
    EXPECT_TRUE(recResult.publication.updates[0].valueEstimated);

    // Match 2 was latest: confirmed with exact Tracker rating
    EXPECT_EQ(recResult.publication.updates[1].matchGuid, "match-2");
    EXPECT_EQ(recResult.publication.updates[1].mmr, 1220);
    EXPECT_EQ(recResult.publication.updates[1].matchesPlayed, 52);
    EXPECT_FALSE(recResult.publication.updates[1].valueEstimated);

    ASSERT_EQ(recResult.span.size(), 2u);
    EXPECT_EQ(recResult.span[0].matchGuid, "match-1");
    EXPECT_EQ(recResult.span[1].matchGuid, "match-2");
    EXPECT_EQ(recResult.span[1].attribution.post.mmr, 1220);
}

TEST(MmrReconcilerTest, AmbiguousDestroyedMatchResolvedByScore) {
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
    ASSERT_EQ(resNew.publication.updates.size(), 1u);
    EXPECT_EQ(resNew.publication.updates[0].matchGuid, "match-new");
    EXPECT_EQ(resNew.publication.updates[0].matchesPlayed, 1);
}

TEST(MmrReconcilerTest, CountDropClosesOldWorkWithoutJoiningTheNextSegment) {
    using namespace database::repository;
    MmrReconciler reconciler;
    reconciler.EnqueuePostMatch("Steam|123", "old", "2v2", 1200, 50, true, true, 1, {"Tracker", 11}, 1, 2);
    reconciler.SetCapture("old", MatchRatingCapture{"session", 1});
    reconciler.EnqueuePostMatch("Steam|123", "new", "2v2", 900, 3, true, true, 1, {"Tracker", 11}, 3, 4);
    reconciler.SetCapture("new", MatchRatingCapture{"session", 2});

    const auto reply = reconciler.ReconcileTrackerResponse(MakeRequest("new"), 909, 4, {}, 1,
                                                           "Steam|123", false, true, nullptr, {"Tracker", 11}, 5);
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
                                                    "Steam|123", false, true, nullptr, {"ServerA", 11}, 3)
                    .span.empty());

    reconciler.EnqueuePostMatch("Steam|123", "new", "2v2", 1310, 99, true, true, 1, {"ServerA", 11}, 4, 5);
    reconciler.SetCapture("new", MatchRatingCapture{"session", 2});
    const auto reply = reconciler.ReconcileTrackerResponse(MakeRequest("new"), 1319, 100, {}, 1,
                                                           "Steam|123", false, true, nullptr, {"ServerA", 11}, 6);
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
                                                           "Steam|123", false, true, nullptr, {"Tracker", 11}, 5);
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
                                                          "Steam|123", false, true, nullptr, {"Tracker", 11}, 3);
    ASSERT_EQ(jump.span.size(), 1u);
    EXPECT_EQ(jump.span.front().attribution.coverage, database::repository::RatingCoverage::ClosedGap);
    EXPECT_FALSE(jump.span.front().attribution.post.mmr);
    reconciler.EnqueuePostMatch("Steam|123", "next", "2v2", 1227, 53, true, false, 1, {"Tracker", 11}, 4, 5);
    reconciler.SetCapture("next", MatchRatingCapture{"session", 2});
    const auto fresh = reconciler.ReconcileTrackerResponse(MakeRequest("next"), 1218, 54, {}, 1,
                                                           "Steam|123", false, true, nullptr, {"Tracker", 11}, 6);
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
                                                               "Steam|123", false, true, nullptr, {"Tracker", 11}, 5);
        ASSERT_EQ(first.span.size(), queuedBefore ? 2u : 1u);
        if (!queuedBefore) enqueueFollower();
        const auto* open = reconciler.GetRecord("next");
        ASSERT_NE(open, nullptr);
        EXPECT_EQ(open->attribution.pre.state, RatingSideState::Observed);
        EXPECT_EQ(open->attribution.pre.mmr, 1211);

        MmrReconciler restarted;
        restarted.Restore({{*open->capture, open->matchGuid, open->primaryId, open->attribution}, "Hero", 4, true, 0});
        const auto confirmed = restarted.ReconcileTrackerResponse(MakeRequest("next"), 1220, 52, {}, 1,
                                                                  "Steam|123", false, true, nullptr, {"Tracker", 11}, 6);
        ASSERT_EQ(confirmed.span.size(), 1u);
        EXPECT_EQ(confirmed.span.front().attribution.pre, first.span.front().attribution.post);
        EXPECT_EQ(confirmed.span.front().attribution.ordinal, 2);
        EXPECT_EQ(confirmed.span.front().attribution.post.mmr, 1220);
    }
}
