#include <gtest/gtest.h>

#include "database/DatabaseManager.hpp"
#include "database/sqlite/Statement.hpp"
#include "RatingSchemaFixture.hpp"
#include "TempDirectory.hpp"

namespace {
    using database::sqlite::Connection;
    using database::sqlite::Statement;
}

TEST(RatingTransfer, MergeArchivesV13AndV14RowsWithoutRetaggingExistingRatings) {
    TempDirectory files;
    for (const int version : {13, 14}) {
        SCOPED_TRACE(version);
        const auto path = (files.path / (std::to_string(version) + ".db")).string();
        {
            DatabaseManager source;
            ASSERT_TRUE(source.Initialize(path));
            Connection db(source.GetRawDb(), false);
            db.Execute(R"(
                INSERT INTO Matches(id, timestamp, arena, our_score, their_score, win, match_guid, playlist_id, gamemode,
                                    rating_generation, rating_owner, rating_order)
                VALUES (1, '2025-12-01 10:00:00', 'DFH Stadium', 2, 1, 1, 'import', 10, '1v1', 'source', 'Steam|source', 1);
                INSERT INTO MatchPlayers(id, match_id, primary_id, name, team, mmr, mmr_estimated)
                VALUES (1, 1, 'Steam|source', 'Source', 0, 1200, 1);
                INSERT INTO MatchRatingAttributions(player_row_id, rating_key, segment, ordinal, coverage, pre_state, post_state)
                VALUES (1, '1v1', 'source-segment', 1, 0, 0, 0);
            )");
            if (version == 13) ASSERT_EQ(RemoveRatingSchemaForLegacyFixture(db.Handle()), SQLITE_OK);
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
