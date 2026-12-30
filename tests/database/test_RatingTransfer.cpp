#include <gtest/gtest.h>

#include "../TestWait.hpp"
#include "database/DatabaseManager.hpp"
#include "database/repository/MatchRatingAttributions.hpp"
#include "database/sqlite/Statement.hpp"
#include "RatingSchemaFixture.hpp"
#include "TempDirectory.hpp"
#include "ui/rml/controller/RatingCellFormat.hpp"

namespace {
    using database::sqlite::Connection;
    using database::sqlite::Statement;
}

TEST(RatingTransfer, MergeKeepsV13RatingsLegacy) {
    TempDirectory files;
    const auto path = (files.path / "legacy.db").string();
    {
        DatabaseManager source;
        ASSERT_TRUE(source.Initialize(path));
        Connection db(source.GetRawDb(), false);
        db.Execute(R"(
            INSERT INTO Matches(id, timestamp, arena, our_score, their_score, win, match_guid, playlist_id, gamemode)
            VALUES (1, '2025-12-01 10:00:00', 'DFH Stadium', 2, 1, 1, 'import', 10, '1v1');
            INSERT INTO MatchPlayers(id, match_id, primary_id, name, team, mmr, mmr_estimated)
            VALUES (1, 1, 'Steam|source', 'Source', 0, 1200, 1);
        )");
        ASSERT_EQ(RemoveRatingSchemaForLegacyFixture(db.Handle()), SQLITE_OK);
    }

    DatabaseManager target;
    ASSERT_TRUE(target.Initialize(":memory:"));
    Connection db(target.GetRawDb(), false);
    db.Execute(R"(
        INSERT INTO Matches(id, match_guid, rating_generation) VALUES (1, 'resident', 'target');
        INSERT INTO MatchPlayers(id, match_id, primary_id) VALUES (1, 1, 'Steam|target');
        INSERT INTO MatchRatingAttributions(player_row_id, rating_key, segment, ordinal, coverage, pre_state, post_state)
        VALUES (1, '1v1', 'target-segment', 1, 0, 0, 0);
    )");
    const auto merged = target.MergeDatabase(path);
    ASSERT_TRUE(merged.success) << merged.error;
    EXPECT_EQ(merged.matchesImported, 1);
    EXPECT_EQ(merged.playersImported, 1);
    Statement imported(db, R"(
        SELECT p.id, p.mmr, p.mmr_estimated, m.rating_generation, m.rating_owner, m.rating_order, r.player_row_id
        FROM Matches m JOIN MatchPlayers p ON p.match_id = m.id
        LEFT JOIN MatchRatingAttributions r ON r.player_row_id = p.id
        WHERE m.match_guid = 'import' AND p.primary_id = 'Steam|source';
    )");
    ASSERT_TRUE(imported.Step());
    EXPECT_NE(imported.Get<int64_t>(0), 1);
    EXPECT_EQ(imported.Get<int>(1), 1200);
    EXPECT_EQ(imported.Get<int>(2), 1);
    EXPECT_TRUE(imported.IsNull(3));
    EXPECT_TRUE(imported.IsNull(4));
    EXPECT_TRUE(imported.IsNull(5));
    EXPECT_TRUE(imported.IsNull(6));
    Statement resident(db, "SELECT segment, coverage FROM MatchRatingAttributions;");
    ASSERT_TRUE(resident.Step());
    EXPECT_EQ(resident.Get<std::string>(0), "target-segment");
    EXPECT_EQ(resident.Get<int>(1), 0);
    EXPECT_FALSE(resident.Step());
}

TEST(RatingTransfer, MergeKeepsV14HistoryAndArchivesOpenWork) {
    using namespace database::repository;
    const std::string account = "Steam|A";
    const auto observed = [](int mmr, int count, int64_t at) {
        return RatingSide{RatingSideState::Observed, mmr, RatingEvidence{"Tracker", at, count, "13", at, at}};
    };
    const auto pre = observed(1146, 29, 1'764'583'190'000);
    const auto post = observed(1128, 30, 1'764'583'210'000);
    const MatchRatingAttribution covered{.ratingKey = "3v3", .segment = "generation:1", .ordinal = 1, .coverage = RatingCoverage::Covered, .pre = pre, .post = post};
    const MatchRatingAttribution pending{.ratingKey = "3v3", .segment = "generation:1", .ordinal = 2, .coverage = RatingCoverage::Open, .counterOriginJson = R"({"count":30,"effectiveFromMs":1764583210000,"effectiveToMs":1764583210000,"receivedAtMs":1764583210000,"scope":"13","source":"Tracker","v":1})", .pendingOutcomeJson = R"({"v":1,"disappeared":false})", .pre = post};
    const MatchRatingAttribution roster{.ratingKey = "3v3", .pre = {RatingSideState::Estimated, 1137}};
    const MatchRatingAttribution resident{.ratingKey = "3v3", .segment = "generation:1", .ordinal = 1, .coverage = RatingCoverage::Open, .pre = pre, .post = {RatingSideState::Estimated, 1155}};
    TempDirectory files;
    const auto sourcePath = (files.path / "source.db").string();
    const auto targetPath = (files.path / "target.db").string();
    DatabaseManager source;
    ASSERT_TRUE(source.Initialize(sourcePath));
    {
        Connection db(source.GetRawDb(), false);
        db.Execute(R"(
            INSERT INTO Sessions(id, account, started_at, ended_at, wins, losses, rating_generation)
            VALUES (1, 'Steam|A', 1764583200, 1764583320, 0, 1, 'generation');
            INSERT INTO Matches(id, timestamp, arena, our_score, their_score, win, match_guid, playlist_id, gamemode,
                                result_pending, rating_generation, rating_owner, rating_order, session_id)
            VALUES (1, '2025-12-01 10:00:00', 'DFH Stadium', 1, 2, 0, 'import-covered', 13, '3v3', 0, 'generation', 'Steam|A', 1, 1),
                   (2, '2025-12-01 10:02:00', 'DFH Stadium', 2, 2, NULL, 'import-pending', 13, '3v3', 1, 'generation', 'Steam|A', 2, 1);
            INSERT INTO MatchPlayers(id, match_id, primary_id, name, team, mmr, mmr_estimated, is_opponent)
            VALUES (1, 1, 'Steam|A', 'Local', 0, 1146, 1, 0),
                   (2, 1, 'Steam|opponent', 'Opponent', 1, 999, 1, 1),
                   (3, 2, 'Steam|A', 'Local', 0, 1128, 1, 0);
        )");
        MatchRatingAttributions ratings(db);
        ratings.Insert(1, covered);
        ratings.Insert(2, roster);
        ratings.Insert(3, pending);
    }
    const auto sourceOpen = source.LoadOpenRatingWork();
    ASSERT_EQ(sourceOpen.size(), 1u);
    EXPECT_EQ(sourceOpen.front().match.matchGuid, "import-pending");
    {
        DatabaseManager target;
        ASSERT_TRUE(target.Initialize(targetPath));
        Connection db(target.GetRawDb(), false);
        db.Execute(R"(
            INSERT INTO Sessions(id, account, started_at, ended_at, wins, losses, source, rating_generation)
            VALUES (1, 'Steam|A', 1764547200, 1764547200, 1, 0, 'live', 'generation');
            INSERT INTO Matches(id, timestamp, arena, our_score, their_score, win, match_guid, playlist_id, gamemode,
                                rating_generation, rating_owner, rating_order, session_id)
            VALUES (1, '2025-12-01 00:00:00', 'DFH Stadium', 3, 1, 1, 'resident', 13, '3v3', 'generation', 'Steam|A', 1, 1);
            INSERT INTO MatchPlayers(id, match_id, primary_id, name, team, mmr, is_opponent)
            VALUES (1, 1, 'Steam|A', 'Local', 0, 1146, 0);
        )");
        MatchRatingAttributions(db).Insert(1, resident);
        const auto merged = target.MergeDatabase(sourcePath);
        ASSERT_TRUE(merged.success) << merged.error;
        EXPECT_EQ(merged.matchesImported, 2);
        EXPECT_EQ(merged.playersImported, 3);
    }

    DatabaseManager target;
    ASSERT_TRUE(target.Initialize(targetPath)) << target.InitializationError();
    MatchDetail before, after;
    ASSERT_TRUE(source.GetMatchDetailByGuid("import-covered", before, account));
    ASSERT_TRUE(target.GetMatchDetailByGuid("import-covered", after, account));
    ASSERT_EQ(before.mmrBefore, 1146);
    ASSERT_EQ(before.mmrAfter, 1128);
    ASSERT_EQ(before.mmrDelta, -18);
    EXPECT_EQ(after.mmrBefore, before.mmrBefore);
    ASSERT_EQ(after.mmrAfter, before.mmrAfter);
    EXPECT_EQ(after.mmrDelta, before.mmrDelta);
    EXPECT_EQ(after.mmrAfterStatus, HistoryRatingStatus::Observed);
    EXPECT_EQ(after.mmrDeltaStatus, HistoryRatingStatus::Observed);
    ASSERT_EQ(after.theirTeam.size(), 1u);
    EXPECT_EQ(after.theirTeam.front().mmr, 1137);
    EXPECT_EQ(after.theirTeam.front().mmrStatus, HistoryRatingStatus::Estimated);
    ASSERT_TRUE(target.GetMatchDetailByGuid("import-pending", after, account));
    EXPECT_TRUE(after.pending);

    const auto recentKey = RecentMatchesKey::View{account, 10};
    for (auto* db : {&source, &target})
        db->RecentMatchesModel().Use(recentKey);
    ASSERT_TRUE(WaitForTestCondition([&] {
        return source.RecentMatchesModel().Read().state == database::ReadState::Ready &&
               target.RecentMatchesModel().Read().state == database::ReadState::Ready;
    }));
    const auto sourceRecent = source.RecentMatchesModel().Read().value;
    const auto targetRecent = target.RecentMatchesModel().Read().value;
    ASSERT_EQ(sourceRecent->size(), 2u);
    ASSERT_EQ(targetRecent->size(), 3u);
    for (size_t i = 0; i < sourceRecent->size(); ++i) {
        const auto& from = (*sourceRecent)[i];
        const auto& to = (*targetRecent)[i];
        EXPECT_EQ(to.matchGuid, from.matchGuid);
        EXPECT_EQ(to.mmr, from.mmr);
        EXPECT_EQ(to.mmrStatus, from.mmrStatus);
        EXPECT_EQ(to.mmrDelta, from.mmrDelta);
        EXPECT_EQ(to.mmrDeltaStatus, from.mmrDeltaStatus);
        EXPECT_EQ(to.pendingTrackerConfirmation, from.pendingTrackerConfirmation);
    }
    EXPECT_TRUE(targetRecent->front().pendingTrackerConfirmation);
    EXPECT_EQ(targetRecent->front().mmr, 0);
    EXPECT_EQ(targetRecent->back().mmr, 1155);
    EXPECT_EQ(targetRecent->back().mmrDelta, 9);
    const auto recentRating = [](const SessionMatchSummary& match) {
        return RmlUiDetail::FormatRatingCell(
                   RmlUiDetail::RatingCellStyle::Recent, match.mmr > 0 ? std::optional{match.mmr} : std::nullopt,
                   match.mmrStatus, match.mmrDelta, match.mmrDeltaStatus, match.pendingTrackerConfirmation)
            .text;
    };
    EXPECT_EQ(recentRating((*targetRecent)[1]), "1128 (-18)");
    EXPECT_EQ(recentRating(targetRecent->front()), DisplayText::kNoValue);

    const auto open = target.LoadOpenRatingWork();
    ASSERT_EQ(open.size(), 1u);
    EXPECT_EQ(open.front().match.matchGuid, "resident");
    EXPECT_EQ(open.front().match.attribution, resident);
    Connection db(target.GetRawDb(), false);
    Statement imported(db, R"(
        SELECT m.rating_generation, m.rating_owner, m.rating_order, m.session_id, s.rating_generation,
               p.id, m.win, m.result_pending
        FROM Matches m JOIN MatchPlayers p ON p.match_id = m.id AND p.primary_id = m.rating_owner
        LEFT JOIN Sessions s ON s.id = m.session_id
        WHERE m.match_guid IN ('import-covered', 'import-pending') ORDER BY m.rating_order;
    )");
    ASSERT_TRUE(imported.Step());
    const auto generation = imported.Get<std::string>(0);
    EXPECT_FALSE(generation.empty());
    EXPECT_NE(generation, "generation");
    EXPECT_EQ(imported.Get<int64_t>(2), 1);
    const auto session = imported.Get<int64_t>(3);
    EXPECT_GT(session, 1);
    EXPECT_EQ(imported.Get<std::string>(4), generation);
    const auto importedCovered = MatchRatingAttributions::Read(db, imported.Get<int64_t>(5));
    ASSERT_TRUE(importedCovered && importedCovered->segment);
    EXPECT_NE(importedCovered->segment, covered.segment);
    auto expectedCovered = covered;
    expectedCovered.segment = importedCovered->segment;
    EXPECT_EQ(*importedCovered, expectedCovered);
    ASSERT_TRUE(imported.Step());
    EXPECT_EQ(imported.Get<std::string>(0), generation);
    EXPECT_EQ(imported.Get<std::string>(1), account);
    EXPECT_EQ(imported.Get<int64_t>(2), 2);
    EXPECT_EQ(imported.Get<int64_t>(3), session);
    EXPECT_TRUE(imported.IsNull(6));
    EXPECT_TRUE(imported.Get<bool>(7));
    auto expectedPending = pending;
    expectedPending.segment = importedCovered->segment;
    expectedPending.coverage = RatingCoverage::ClosedGap;
    EXPECT_EQ(MatchRatingAttributions::Read(db, imported.Get<int64_t>(5)), expectedPending);
    EXPECT_FALSE(imported.Step());

    Statement residentSession(db, "SELECT wins, losses, rating_generation FROM Sessions WHERE id = 1;");
    ASSERT_TRUE(residentSession.Step());
    EXPECT_EQ(residentSession.Get<int>(0), 1);
    EXPECT_EQ(residentSession.Get<int>(1), 0);
    EXPECT_EQ(residentSession.Get<std::string>(2), "generation");
}

TEST(RatingTransfer, MergeKeepsUnknownOutcomesNullAndSkipsDuplicateGuidlessRows) {
    TempDirectory files;
    const auto path = (files.path / "source.db").string();
    {
        DatabaseManager source;
        ASSERT_TRUE(source.Initialize(path));
        Connection db(source.GetRawDb(), false);
        db.Execute(R"(
            INSERT INTO Matches(timestamp, arena, our_score, their_score, win, result_pending)
            VALUES ('2025-12-01 10:00:00', 'DFH Stadium', 2, 2, NULL, 1);
        )");
    }
    DatabaseManager target;
    ASSERT_TRUE(target.Initialize(":memory:"));
    ASSERT_EQ(target.MergeDatabase(path).matchesImported, 1);
    Connection db(target.GetRawDb(), false);
    {
        Statement imported(db, "SELECT win, result_pending FROM Matches;");
        ASSERT_TRUE(imported.Step());
        EXPECT_TRUE(imported.IsNull(0));
        EXPECT_EQ(imported.Get<int>(1), 1);
    }
    const auto repeated = target.MergeDatabase(path);
    ASSERT_TRUE(repeated.success) << repeated.error;
    EXPECT_EQ(repeated.matchesImported, 0);
    EXPECT_EQ(repeated.matchesSkipped, 1);
}
