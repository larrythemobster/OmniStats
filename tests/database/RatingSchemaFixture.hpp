#pragma once

#include <sqlite3.h>

inline int RemoveRatingSchemaForLegacyFixture(sqlite3* db) {
    return sqlite3_exec(db, R"(
        BEGIN;
        DROP TABLE MatchRatingAttributions;
        DROP INDEX idx_matches_rating_generation;
        DROP INDEX idx_sessions_rating_generation;
        ALTER TABLE Matches DROP COLUMN rating_generation;
        ALTER TABLE Matches DROP COLUMN rating_owner;
        ALTER TABLE Matches DROP COLUMN rating_order;
        ALTER TABLE Sessions DROP COLUMN rating_generation;
        PRAGMA user_version = 13;
        COMMIT;
    )",
                        nullptr, nullptr, nullptr);
}
