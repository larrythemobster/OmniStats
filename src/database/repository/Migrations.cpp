#include "Migrations.hpp"
#include "MatchRatingAttributions.hpp"
#include "core/game/ArenaNames.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "database/sqlite/Statement.hpp"
#include "database/sqlite/Transaction.hpp"
#include <chrono>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace database::repository {

    void Migrations::WriteBackup(sqlite::Connection& source, const fs::path& path) {
        uint64_t suffix;
        sqlite3_randomness(sizeof(suffix), &suffix);
        fs::path temporary = path;
        temporary += ".tmp-" + std::to_string(suffix);
        try {
            const auto utf8 = temporary.u8string();
            auto target = sqlite::Connection::Open(std::string(utf8.begin(), utf8.end()));
            auto* backup = sqlite3_backup_init(target.Handle(), "main", source.Handle(), "main");
            if (!backup) {
                throw sqlite::SqliteError::FromDb(target.Handle(), sqlite3_errcode(target.Handle()));
            }
            const int copied = sqlite3_backup_step(backup, -1);
            const int finished = sqlite3_backup_finish(backup);
            if (copied != SQLITE_DONE || finished != SQLITE_OK) {
                const int error = finished != SQLITE_OK ? finished : copied;
                throw sqlite::SqliteError(error, sqlite3_errstr(error));
            }
            target.Close();
            fs::rename(temporary, path);
        } catch (...) {
            std::error_code ignored;
            fs::remove(temporary, ignored);
            throw;
        }
    }

    namespace {

        fs::path DatabaseFile(sqlite::Connection& db) {
            const char* filename = sqlite3_db_filename(db.Handle(), "main");
            return filename ? fs::path(reinterpret_cast<const char8_t*>(filename)) : fs::path{};
        }

        std::string QuoteIdentifier(std::string_view name) {
            std::string quoted = "\"";
            for (const char c : name) {
                if (c == '"') quoted += '"';
                quoted += c;
            }
            quoted += '"';
            return quoted;
        }

        struct ForeignKeyViolation {
            std::string table;
            std::optional<int64_t> rowId;
            int foreignKeyId = 0;
        };

        std::vector<ForeignKeyViolation> ListForeignKeyViolations(sqlite::Connection& db) {
            std::vector<ForeignKeyViolation> violations;
            sqlite::Statement stmt(db, "SELECT \"table\", rowid, fkid FROM pragma_foreign_key_check;");
            while (stmt.Step()) {
                violations.push_back({stmt.Get<std::string>(0), stmt.Get<std::optional<int64_t>>(1), stmt.Get<int>(2)});
            }
            return violations;
        }

        // A nullable reference is cleared; a row that cannot exist without its parent is deleted.
        bool RepairForeignKeyViolation(sqlite::Connection& db, const ForeignKeyViolation& violation) {
            if (!violation.rowId) return false;
            std::vector<std::string> columns;
            {
                sqlite::Statement fk(db, "SELECT \"from\" FROM pragma_foreign_key_list(?1) WHERE id = ?2;");
                fk.Bind(1, violation.table);
                fk.Bind(2, violation.foreignKeyId);
                while (fk.Step())
                    columns.push_back(fk.Get<std::string>(0));
            }
            if (columns.empty()) return false;

            bool nullable = true;
            {
                sqlite::Statement info(db, "SELECT \"notnull\", pk FROM pragma_table_info(?1) WHERE name = ?2;");
                for (const auto& column : columns) {
                    info.Reset();
                    info.Bind(1, violation.table);
                    info.Bind(2, column);
                    if (!info.Step() || info.Get<int>(0) != 0 || info.Get<int>(1) != 0) nullable = false;
                }
            }

            std::string sql;
            if (nullable) {
                sql = "UPDATE " + QuoteIdentifier(violation.table) + " SET ";
                for (size_t i = 0; i < columns.size(); ++i) {
                    if (i > 0) sql += ", ";
                    sql += QuoteIdentifier(columns[i]) + " = NULL";
                }
                sql += " WHERE rowid = ?1;";
            } else {
                sql = "DELETE FROM " + QuoteIdentifier(violation.table) + " WHERE rowid = ?1;";
            }
            sqlite::Statement fix(db, sql);
            fix.Bind(1, *violation.rowId);
            fix.Execute();
            return true;
        }

        struct MigrationStep {
            int version = 0;
            const char* sql = nullptr;
            bool (*apply)(sqlite::Connection& db, std::string& error) = nullptr;
        };

        constexpr const char* kMigrationV1Sql = R"(
    CREATE TABLE IF NOT EXISTS Matches (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        timestamp DATETIME DEFAULT CURRENT_TIMESTAMP,
        arena TEXT,
        our_score INTEGER,
        their_score INTEGER,
        win BOOLEAN,
        match_guid TEXT,
        playlist_id INTEGER,
        gamemode TEXT,
        player_count INTEGER,
        result_pending BOOLEAN DEFAULT 0
    );
    CREATE TABLE IF NOT EXISTS MatchPlayers (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        match_id INTEGER,
        primary_id TEXT,
        name TEXT,
        team INTEGER,
        mmr INTEGER,
        mmr_estimated BOOLEAN DEFAULT 0,
        is_opponent BOOLEAN DEFAULT 0,
        FOREIGN KEY(match_id) REFERENCES Matches(id)
    );
    CREATE TABLE IF NOT EXISTS Settings (
        key TEXT PRIMARY KEY,
        value TEXT
    );
)";

        bool ApplyMigrationV1(sqlite::Connection& db, std::string& error) {
            try {
                if (!db.TableHasColumn("Matches", "playlist_id")) {
                    db.Execute("ALTER TABLE Matches ADD COLUMN playlist_id INTEGER;");
                }
                if (!db.TableHasColumn("MatchPlayers", "mmr_estimated")) {
                    db.Execute("ALTER TABLE MatchPlayers ADD COLUMN mmr_estimated BOOLEAN DEFAULT 0;");
                }
                if (!db.TableHasColumn("Matches", "result_pending")) {
                    db.Execute("ALTER TABLE Matches ADD COLUMN result_pending BOOLEAN DEFAULT 0;");
                }
                const char* createIndexes = R"(
            CREATE INDEX IF NOT EXISTS idx_matchplayers_primary_id ON MatchPlayers(primary_id);
            CREATE INDEX IF NOT EXISTS idx_matchplayers_match_id ON MatchPlayers(match_id);
            CREATE INDEX IF NOT EXISTS idx_mp_primary_match ON MatchPlayers(primary_id, match_id);
            CREATE INDEX IF NOT EXISTS idx_matches_timestamp ON Matches(timestamp);
            CREATE INDEX IF NOT EXISTS idx_matches_gamemode ON Matches(gamemode);
            CREATE INDEX IF NOT EXISTS idx_matches_playlist_id ON Matches(playlist_id);
        )";
                db.Execute(createIndexes);
                return true;
            } catch (const std::exception& e) {
                error = e.what();
                return false;
            }
        }

        constexpr const char* kMigrationV2Sql = R"(
    CREATE INDEX IF NOT EXISTS idx_mp_primary_match ON MatchPlayers(primary_id, match_id);
    CREATE TABLE MatchPlayerStats (
        match_id INTEGER NOT NULL REFERENCES Matches(id) ON DELETE CASCADE,
        primary_id TEXT NOT NULL,
        score INTEGER, goals INTEGER, assists INTEGER, saves INTEGER, shots INTEGER, demos INTEGER,
        touches INTEGER, car_touches INTEGER, max_goal_speed REAL, fastest_goal_time REAL,
        PRIMARY KEY(match_id, primary_id)
    );
    CREATE TABLE MatchLocalStats (
        match_id INTEGER PRIMARY KEY REFERENCES Matches(id) ON DELETE CASCADE,
        boost_collected INTEGER, demoed INTEGER, crossbars INTEGER, hardest_crossbar REAL,
        max_ball_speed REAL, own_goals INTEGER, duration_seconds REAL, overtime_seconds REAL,
        stats_version INTEGER NOT NULL DEFAULT 1
    );
    CREATE INDEX IF NOT EXISTS idx_mps_primary_match ON MatchPlayerStats(primary_id, match_id);
)";

        constexpr const char* kMigrationV3Sql = R"(
    CREATE TABLE Sessions (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        account TEXT NOT NULL,
        started_at INTEGER,
        ended_at INTEGER,
        wins INTEGER,
        losses INTEGER,
        mmr_change_json TEXT,
        totals_json TEXT,
        source TEXT NOT NULL DEFAULT 'live'
    );
)";

        bool ApplyMigrationV3(sqlite::Connection& db, std::string& error) {
            try {
                if (!db.TableHasColumn("Matches", "session_id")) {
                    db.Execute("ALTER TABLE Matches ADD COLUMN session_id INTEGER REFERENCES Sessions(id);");
                }
                db.Execute("CREATE INDEX IF NOT EXISTS idx_matches_session ON Matches(session_id);");
                db.Execute("CREATE INDEX IF NOT EXISTS idx_sessions_account_ended ON Sessions(account, ended_at DESC, id DESC);");
                return true;
            } catch (const std::exception& e) {
                error = e.what();
                return false;
            }
        }

        constexpr const char* kMigrationV4Sql = R"(
    CREATE TABLE IF NOT EXISTS ReplayUploads (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        file_path TEXT NOT NULL UNIQUE,
        file_name TEXT NOT NULL,
        match_guid TEXT,
        state TEXT NOT NULL DEFAULT 'pending',
        attempts INTEGER NOT NULL DEFAULT 0,
        next_attempt_at INTEGER NOT NULL DEFAULT 0,
        last_http_status INTEGER NOT NULL DEFAULT 0,
        last_error TEXT,
        ballchasing_id TEXT,
        ballchasing_url TEXT,
        created_at INTEGER NOT NULL,
        updated_at INTEGER NOT NULL
    );
    CREATE INDEX IF NOT EXISTS idx_replay_uploads_match_guid ON ReplayUploads(match_guid);
    CREATE INDEX IF NOT EXISTS idx_replay_uploads_state ON ReplayUploads(state);
)";

        constexpr const char* kMigrationV5Sql = R"(
    CREATE TABLE IF NOT EXISTS TrackedAccounts (
        primary_id TEXT PRIMARY KEY NOT NULL,
        platform TEXT NOT NULL,
        platform_account_id TEXT NOT NULL,
        nickname TEXT NOT NULL DEFAULT '',
        last_known_name TEXT,
        created_at INTEGER NOT NULL,
        last_seen_at INTEGER,
        last_refresh_attempt_at INTEGER,
        last_successful_refresh_at INTEGER,
        sort_order INTEGER NOT NULL DEFAULT 0,
        discovery_source TEXT NOT NULL DEFAULT 'manual',
        UNIQUE(platform, platform_account_id)
    );
    CREATE TABLE IF NOT EXISTS TrackedAccountRanks (
        primary_id TEXT NOT NULL REFERENCES TrackedAccounts(primary_id) ON DELETE CASCADE,
        playlist_key TEXT NOT NULL,
        mmr INTEGER,
        rank_tier TEXT,
        matches_played INTEGER,
        source TEXT,
        fetched_at INTEGER NOT NULL,
        PRIMARY KEY(primary_id, playlist_key)
    );
    CREATE INDEX IF NOT EXISTS idx_tracked_accounts_sort_order_created_at ON TrackedAccounts(sort_order, created_at);
)";

        constexpr const char* kMigrationV6Sql = R"(
    CREATE TABLE IF NOT EXISTS PlayerNotes (
        platform TEXT NOT NULL,
        account_id TEXT NOT NULL,
        splitscreen INTEGER NOT NULL DEFAULT 0,
        note TEXT NOT NULL,
        last_known_name TEXT NOT NULL DEFAULT '',
        created_at INTEGER NOT NULL,
        updated_at INTEGER NOT NULL,
        PRIMARY KEY (platform, account_id, splitscreen)
    );
)";

        constexpr const char* kMigrationV7Sql = R"(
    CREATE INDEX IF NOT EXISTS idx_matches_match_guid ON Matches(match_guid);
)";

        constexpr const char* kMigrationV8Sql = R"(
    CREATE TABLE IF NOT EXISTS MatchEvents (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        match_id INTEGER NOT NULL REFERENCES Matches(id) ON DELETE CASCADE,
        match_guid TEXT NOT NULL DEFAULT '',
        event_type TEXT NOT NULL,
        observed_at_ms INTEGER NOT NULL,
        match_clock_seconds REAL,
        actor_id TEXT,
        actor_name TEXT,
        secondary_id TEXT,
        secondary_name TEXT,
        team INTEGER,
        value REAL,
        ball_speed REAL,
        source TEXT NOT NULL,
        event_key TEXT,
        format_version INTEGER NOT NULL DEFAULT 1,
        UNIQUE(match_id, event_key)
    );
    CREATE INDEX IF NOT EXISTS idx_matchevents_match_time ON MatchEvents(match_id, observed_at_ms, id);
)";

        constexpr const char* kMigrationV9Sql = R"(
    CREATE TABLE IF NOT EXISTS TrackedAccountRankObservations (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        primary_id TEXT NOT NULL REFERENCES TrackedAccounts(primary_id) ON DELETE CASCADE,
        playlist_key TEXT NOT NULL,
        mmr INTEGER NOT NULL CHECK(mmr > 0),
        rank_tier TEXT,
        matches_played INTEGER,
        source TEXT,
        observed_at INTEGER NOT NULL CHECK(observed_at > 0),
        UNIQUE(primary_id, playlist_key, observed_at, mmr)
    );
    CREATE INDEX IF NOT EXISTS idx_account_rank_obs_series
        ON TrackedAccountRankObservations(primary_id, playlist_key, observed_at, id);
    INSERT OR IGNORE INTO TrackedAccountRankObservations
        (primary_id, playlist_key, mmr, rank_tier, matches_played, source, observed_at)
    SELECT primary_id, playlist_key, mmr, rank_tier, matches_played, source, fetched_at
    FROM TrackedAccountRanks WHERE mmr > 0 AND fetched_at > 0;
)";

        constexpr const char* kMigrationV10Sql = R"(
    CREATE TABLE IF NOT EXISTS PlayerTags (
        platform TEXT NOT NULL,
        account_id TEXT NOT NULL,
        splitscreen INTEGER NOT NULL DEFAULT 0,
        tag TEXT NOT NULL COLLATE NOCASE,
        created_at INTEGER NOT NULL,
        PRIMARY KEY(platform, account_id, splitscreen, tag)
    );
    CREATE INDEX IF NOT EXISTS idx_player_tags_identity ON PlayerTags(platform, account_id, splitscreen);
)";

        constexpr const char* kMigrationV11Sql = R"(
    CREATE TABLE IF NOT EXISTS MatchAnalytics (
        match_id INTEGER PRIMARY KEY REFERENCES Matches(id) ON DELETE CASCADE,
        format_version INTEGER NOT NULL,
        data TEXT NOT NULL
    );
)";

        constexpr const char* kMigrationV12Sql = R"(
    CREATE TABLE IF NOT EXISTS Seasons (
        season INTEGER PRIMARY KEY,
        starts_at INTEGER NOT NULL,
        ends_at INTEGER NOT NULL,
        source TEXT NOT NULL,
        updated_at INTEGER NOT NULL DEFAULT (unixepoch())
    );
    CREATE TABLE IF NOT EXISTS TrackedAccountRewards (
        primary_id TEXT NOT NULL REFERENCES TrackedAccounts(primary_id) ON DELETE CASCADE,
        season INTEGER NOT NULL,
        level INTEGER NOT NULL,
        wins INTEGER NOT NULL,
        observed_at INTEGER NOT NULL,
        PRIMARY KEY(primary_id, season)
    );
    CREATE TABLE IF NOT EXISTS RankedSeasonObservation (
        primary_id TEXT NOT NULL REFERENCES TrackedAccounts(primary_id) ON DELETE CASCADE,
        playlist_key TEXT NOT NULL,
        matches_played INTEGER NOT NULL,
        observed_at INTEGER NOT NULL,
        PRIMARY KEY(primary_id, playlist_key)
    );
)";

        constexpr const char* kMigrationV13Sql = R"(
    CREATE TABLE IF NOT EXISTS ImportedEncounters (
        account TEXT NOT NULL,
        primary_id TEXT NOT NULL,
        playlist_id INTEGER NOT NULL,
        name TEXT NOT NULL,
        wins_with INTEGER NOT NULL DEFAULT 0,
        losses_with INTEGER NOT NULL DEFAULT 0,
        wins_against INTEGER NOT NULL DEFAULT 0,
        losses_against INTEGER NOT NULL DEFAULT 0,
        last_seen INTEGER NOT NULL DEFAULT 0,
        PRIMARY KEY(account, primary_id, playlist_id)
    );
)";

        constexpr const char* kMigrationV14Sql = R"(
    ALTER TABLE Matches ADD COLUMN rating_generation TEXT;
    ALTER TABLE Matches ADD COLUMN rating_owner TEXT;
    ALTER TABLE Matches ADD COLUMN rating_order INTEGER;
    ALTER TABLE Sessions ADD COLUMN rating_generation TEXT;
    CREATE INDEX idx_matches_rating_generation
        ON Matches(rating_generation, rating_order) WHERE rating_generation IS NOT NULL;
    CREATE UNIQUE INDEX idx_sessions_rating_generation
        ON Sessions(rating_generation) WHERE rating_generation IS NOT NULL;

    CREATE TABLE MatchRatingAttributions (
        player_row_id INTEGER PRIMARY KEY REFERENCES MatchPlayers(id) ON DELETE CASCADE,
        rating_key TEXT NOT NULL CHECK (rating_key <> ''),
        segment TEXT,
        ordinal INTEGER,
        coverage INTEGER,
        counter_origin_json TEXT,
        pending_outcome_json TEXT,
        pre_state INTEGER NOT NULL CHECK (pre_state IN (0,1,2)),
        pre_mmr INTEGER,
        pre_evidence_json TEXT,
        post_state INTEGER NOT NULL CHECK (post_state IN (0,1,2)),
        post_mmr INTEGER,
        post_evidence_json TEXT,
        CHECK ((pre_state=0 AND pre_mmr IS NULL AND pre_evidence_json IS NULL)
            OR (pre_state=1 AND pre_mmr IS NOT NULL AND pre_mmr>0)
            OR (pre_state=2 AND pre_mmr IS NOT NULL AND pre_mmr>0 AND pre_evidence_json IS NOT NULL)),
        CHECK ((post_state=0 AND post_mmr IS NULL AND post_evidence_json IS NULL)
            OR (post_state=1 AND post_mmr IS NOT NULL AND post_mmr>0 AND post_evidence_json IS NULL)
            OR (post_state=2 AND post_mmr IS NOT NULL AND post_mmr>0 AND post_evidence_json IS NOT NULL)),
        CHECK ((segment IS NULL AND ordinal IS NULL AND coverage IS NULL
                AND counter_origin_json IS NULL AND pending_outcome_json IS NULL AND post_state=0)
            OR (segment IS NOT NULL AND ordinal IS NOT NULL AND ordinal>0
                AND coverage IS NOT NULL AND coverage IN (0,1,2)))
    );
    CREATE UNIQUE INDEX idx_matchrating_segment_order
        ON MatchRatingAttributions(segment, ordinal) WHERE segment IS NOT NULL;
    CREATE INDEX idx_matchrating_open_segment
        ON MatchRatingAttributions(segment, ordinal) WHERE coverage = 0;
)";

        constexpr const char* kMigrationV16Sql = R"(
    CREATE TABLE IF NOT EXISTS ProCoachingReports (
        account TEXT NOT NULL CHECK (account <> ''),
        playlist_id INTEGER NOT NULL,
        first_match_id INTEGER NOT NULL REFERENCES Matches(id) ON DELETE CASCADE,
        last_match_at INTEGER NOT NULL,
        session_matches INTEGER NOT NULL CHECK (session_matches > 0),
        baseline_matches INTEGER NOT NULL CHECK (baseline_matches >= 0),
        saved_at INTEGER NOT NULL,
        PRIMARY KEY(account, playlist_id, first_match_id)
    );
    CREATE INDEX IF NOT EXISTS idx_pro_coaching_recent ON ProCoachingReports(account, playlist_id, last_match_at);
    CREATE INDEX IF NOT EXISTS idx_pro_coaching_match ON ProCoachingReports(first_match_id);
    CREATE TABLE IF NOT EXISTS ProCoachingFindings (
        account TEXT NOT NULL,
        playlist_id INTEGER NOT NULL,
        first_match_id INTEGER NOT NULL,
        finding_id TEXT NOT NULL CHECK (finding_id <> ''),
        kind INTEGER NOT NULL CHECK (kind IN (0,1,2)),
        severity INTEGER NOT NULL,
        value REAL NOT NULL,
        baseline REAL NOT NULL,
        sample_matches INTEGER NOT NULL,
        baseline_matches INTEGER NOT NULL,
        practice TEXT NOT NULL DEFAULT '',
        PRIMARY KEY(account, playlist_id, first_match_id, finding_id),
        FOREIGN KEY(account, playlist_id, first_match_id)
            REFERENCES ProCoachingReports(account, playlist_id, first_match_id) ON DELETE CASCADE
    );
    CREATE TABLE IF NOT EXISTS ProChallenges (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        account TEXT NOT NULL CHECK (account <> ''),
        playlist_id INTEGER NOT NULL,
        metric TEXT NOT NULL CHECK (metric <> ''),
        target REAL NOT NULL,
        baseline REAL NOT NULL,
        baseline_matches INTEGER NOT NULL CHECK (baseline_matches >= 0),
        higher_is_better INTEGER NOT NULL CHECK (higher_is_better IN (0,1)),
        game_count INTEGER NOT NULL CHECK (game_count IN (5,10)),
        status INTEGER NOT NULL DEFAULT 0 CHECK (status IN (0,1,2,3)),
        source_finding TEXT NOT NULL DEFAULT '',
        started_at INTEGER NOT NULL,
        ended_at INTEGER,
        CHECK ((status = 0) = (ended_at IS NULL))
    );
    CREATE UNIQUE INDEX IF NOT EXISTS idx_pro_challenges_one_active ON ProChallenges(account) WHERE status = 0;
    CREATE INDEX IF NOT EXISTS idx_pro_challenges_account ON ProChallenges(account, started_at);
    CREATE TABLE IF NOT EXISTS ProChallengeMatches (
        challenge_id INTEGER NOT NULL REFERENCES ProChallenges(id) ON DELETE CASCADE,
        match_id INTEGER NOT NULL REFERENCES Matches(id) ON DELETE CASCADE,
        value REAL NOT NULL,
        met INTEGER NOT NULL CHECK (met IN (0,1)),
        recorded_at INTEGER NOT NULL,
        PRIMARY KEY(challenge_id, match_id)
    );
    CREATE INDEX IF NOT EXISTS idx_pro_challenge_matches_match ON ProChallengeMatches(match_id);
    CREATE TABLE IF NOT EXISTS ProRankGoals (
        account TEXT NOT NULL CHECK (account <> ''),
        playlist_id INTEGER NOT NULL,
        target_tier INTEGER NOT NULL CHECK (target_tier > 0),
        target_mmr INTEGER CHECK (target_mmr IS NULL OR target_mmr > 0),
        updated_at INTEGER NOT NULL,
        PRIMARY KEY(account, playlist_id)
    );
)";

        bool ApplyMigrationV15(sqlite::Connection& db, std::string& error) {
            try {
                if (!db.TableHasColumn("ReplayUploads", "analysis_version"))
                    db.Execute("ALTER TABLE ReplayUploads ADD COLUMN analysis_version INTEGER NOT NULL DEFAULT 0;");
                return true;
            } catch (const std::exception& e) {
                error = e.what();
                return false;
            }
        }

        bool ApplyMigrationV17(sqlite::Connection& db, std::string&) {
            if (!db.TableHasColumn("ProCoachingReports", "goal_shown_at"))
                db.Execute("ALTER TABLE ProCoachingReports ADD COLUMN goal_shown_at INTEGER;");
            if (!db.TableHasColumn("ReplayUploads", "destination_fingerprint"))
                db.Execute("ALTER TABLE ReplayUploads ADD COLUMN destination_fingerprint TEXT NOT NULL DEFAULT '';");
            if (!db.TableHasColumn("ReplayUploads", "visibility"))
                db.Execute("ALTER TABLE ReplayUploads ADD COLUMN visibility TEXT NOT NULL DEFAULT '';");
            if (!db.TableHasColumn("ReplayUploads", "keep_private"))
                db.Execute("ALTER TABLE ReplayUploads ADD COLUMN keep_private INTEGER NOT NULL DEFAULT 0;");
            if (!db.TableHasColumn("ReplayUploads", "lifetime_attempts")) {
                db.Execute("ALTER TABLE ReplayUploads ADD COLUMN lifetime_attempts INTEGER NOT NULL DEFAULT 0;");
                db.Execute("UPDATE ReplayUploads SET lifetime_attempts = attempts WHERE attempts > 0;");
            }
            // Never infer who should receive an older replay from today's settings.
            db.Execute(R"(
                UPDATE ReplayUploads SET state = 'review'
                WHERE state IN ('pending', 'uploading', 'failed')
                  AND (destination_fingerprint = '' OR visibility NOT IN ('private', 'unlisted', 'public'));
                DROP INDEX IF EXISTS idx_replay_uploads_match_guid;
                CREATE INDEX idx_replay_uploads_match_guid ON ReplayUploads(match_guid COLLATE NOCASE);
                CREATE TABLE IF NOT EXISTS ReplayUploadCooldowns (
                    destination_fingerprint TEXT PRIMARY KEY,
                    retry_at INTEGER NOT NULL,
                    reason TEXT NOT NULL
                );
            )");
            return true;
        }

        const std::vector<MigrationStep> kMigrations = {
            {1, kMigrationV1Sql, ApplyMigrationV1},
            {2, kMigrationV2Sql},
            {3, kMigrationV3Sql, ApplyMigrationV3},
            {4, kMigrationV4Sql},
            {5, kMigrationV5Sql},
            {6, kMigrationV6Sql},
            {7, kMigrationV7Sql},
            {8, kMigrationV8Sql},
            {9, kMigrationV9Sql},
            {10, kMigrationV10Sql},
            {11, kMigrationV11Sql},
            {12, kMigrationV12Sql},
            {13, kMigrationV13Sql},
            {14, kMigrationV14Sql},
            {15, nullptr, ApplyMigrationV15},
            {16, kMigrationV16Sql},
            {17, nullptr, ApplyMigrationV17},
        };

        // Older writers kept the roster sample instead of the reconciled opening of a covered match.
        // Only an adjacent covered estimate in the same stream can supply that missing boundary.
        void RepairEstimatedOpenings(sqlite::Connection& db) {
            sqlite::Statement candidates(db, R"(
                SELECT r.player_row_id, prior.player_row_id, m.playlist_id, pm.playlist_id
                FROM MatchRatingAttributions r
                JOIN MatchRatingAttributions prior ON prior.segment = r.segment AND prior.ordinal = r.ordinal - 1
                    AND prior.rating_key = r.rating_key
                JOIN MatchPlayers p ON p.id = r.player_row_id
                JOIN Matches m ON m.id = p.match_id AND m.rating_owner = p.primary_id
                JOIN MatchPlayers pp ON pp.id = prior.player_row_id AND pp.primary_id = p.primary_id
                JOIN Matches pm ON pm.id = pp.match_id AND pm.rating_owner = pp.primary_id
                WHERE r.player_row_id > ?1 AND r.segment <> '' AND r.coverage = 1 AND prior.coverage = 1
                  AND r.pre_state = 1 AND prior.post_state = 1 AND r.pre_mmr <> prior.post_mmr
                  AND r.pre_evidence_json IS NOT NULL AND r.counter_origin_json IS NULL
                  AND prior.pre_state <> 0 AND r.post_state <> 0
                  AND r.pending_outcome_json IS NULL AND prior.pending_outcome_json IS NULL
                  AND m.result_pending = 0 AND pm.result_pending = 0 AND m.win IN (0,1) AND pm.win IN (0,1)
                  AND m.rating_owner <> '' AND m.id <> pm.id
                  AND m.playlist_id IS NOT NULL AND pm.playlist_id IS NOT NULL
                ORDER BY r.player_row_id;
            )");
            sqlite::Statement repair(db, R"(
                UPDATE MatchRatingAttributions
                SET pre_mmr = ?2, pre_evidence_json = json_insert(pre_evidence_json,
                    '$.rosterMmr', ?3, '$.rosterReceivedAtMs', ?4)
                WHERE player_row_id = ?1;
            )");
            candidates.Bind(1, 0);
            while (candidates.Step()) {
                const auto id = candidates.Get<int64_t>(0);
                auto current = MatchRatingAttributions::Read(db, id);
                if (!current || !current->pre.evidence || current->pre.evidence->rosterMmr) continue;
                const auto* playlist = PlaylistMetadata::Find(candidates.Get<int>(2));
                const auto* priorPlaylist = PlaylistMetadata::Find(candidates.Get<int>(3));
                if (!playlist || !priorPlaylist || current->ratingKey != playlist->mmrKey ||
                    current->ratingKey != priorPlaylist->mmrKey) continue;
                const auto prior = MatchRatingAttributions::Read(db, candidates.Get<int64_t>(1));
                if (!prior) continue;

                // Resume by primary key so we never update a table under an active scan.
                candidates.Reset();
                current->pre.SetEstimatedMmr(*prior->post.mmr);
                repair.Bind(1, id);
                repair.Bind(2, current->pre.mmr);
                repair.Bind(3, current->pre.evidence->rosterMmr);
                repair.Bind(4, current->pre.evidence->rosterReceivedAtMs);
                repair.Execute();
                candidates.Bind(1, id);
            }
        }

        bool ValidateLatestSchema(sqlite::Connection& db, std::string& error) {
            static constexpr struct {
                const char* name;
                std::string_view columns;
            } kRequiredTables[] = {
                {"Matches", "id timestamp arena our_score their_score win match_guid playlist_id gamemode player_count "
                            "result_pending session_id rating_generation rating_owner rating_order"},
                {"MatchPlayers", "id match_id primary_id name team mmr mmr_estimated"},
                {"Settings", "key value"},
                {"MatchPlayerStats", "match_id primary_id score goals assists saves shots demos touches car_touches max_goal_speed fastest_goal_time"},
                {"MatchLocalStats", "match_id boost_collected demoed crossbars hardest_crossbar max_ball_speed own_goals duration_seconds "
                                    "overtime_seconds stats_version"},
                {"Sessions", "id account started_at ended_at wins losses mmr_change_json totals_json source rating_generation"},
                {"ReplayUploads", "id file_path file_name match_guid state attempts next_attempt_at last_http_status last_error "
                                  "ballchasing_id ballchasing_url created_at updated_at analysis_version destination_fingerprint "
                                  "visibility keep_private lifetime_attempts"},
                {"ReplayUploadCooldowns", "destination_fingerprint retry_at reason"},
                {"TrackedAccounts", "primary_id platform platform_account_id nickname last_known_name created_at last_seen_at "
                                    "last_refresh_attempt_at last_successful_refresh_at sort_order discovery_source"},
                {"TrackedAccountRanks", "primary_id playlist_key mmr rank_tier matches_played source fetched_at"},
                {"PlayerNotes", "platform account_id splitscreen note last_known_name created_at updated_at"},
                {"MatchEvents", "id match_id match_guid event_type observed_at_ms match_clock_seconds actor_id actor_name secondary_id "
                                "secondary_name team value ball_speed source event_key format_version"},
                {"TrackedAccountRankObservations", "id primary_id playlist_key mmr rank_tier matches_played source observed_at"},
                {"PlayerTags", "platform account_id splitscreen tag created_at"},
                {"MatchAnalytics", "match_id format_version data"},
                {"Seasons", "season starts_at ends_at source updated_at"},
                {"TrackedAccountRewards", "primary_id season level wins observed_at"},
                {"RankedSeasonObservation", "primary_id playlist_key matches_played observed_at"},
                {"ImportedEncounters", "account primary_id playlist_id name wins_with losses_with wins_against losses_against last_seen"},
                {"MatchRatingAttributions", "player_row_id rating_key segment ordinal coverage counter_origin_json pending_outcome_json "
                                            "pre_state pre_mmr pre_evidence_json post_state post_mmr post_evidence_json"},
                {"ProCoachingReports", "account playlist_id first_match_id last_match_at session_matches baseline_matches saved_at goal_shown_at"},
                {"ProCoachingFindings", "account playlist_id first_match_id finding_id kind severity value baseline sample_matches "
                                        "baseline_matches practice"},
                {"ProChallenges", "id account playlist_id metric target baseline baseline_matches higher_is_better game_count status "
                                  "source_finding started_at ended_at"},
                {"ProChallengeMatches", "challenge_id match_id value met recorded_at"},
                {"ProRankGoals", "account playlist_id target_tier target_mmr updated_at"},
            };

            constexpr const char* prefix = "The OmniStats database schema is incomplete: ";
            try {
                db.Execute(kMigrationV11Sql);
                sqlite::Statement table(db, "SELECT 1 FROM main.sqlite_schema WHERE type = 'table' AND name = ?1 COLLATE NOCASE;");
                sqlite::Statement column(db, "SELECT 1 FROM pragma_table_info(?1, 'main') WHERE name = ?2 COLLATE NOCASE;");
                for (const auto& required : kRequiredTables) {
                    table.Reset();
                    table.Bind(1, required.name);
                    if (!table.Step()) {
                        error = std::string(prefix) + "missing table " + required.name + ".";
                        return false;
                    }
                    auto columns = required.columns;
                    while (!columns.empty()) {
                        const auto separator = columns.find(' ');
                        const auto name = columns.substr(0, separator);
                        column.Bind(1, required.name);
                        column.Bind(2, name);
                        if (!column.Step()) {
                            error = std::string(prefix) + "missing column " + required.name + ".";
                            error += name;
                            error += '.';
                            return false;
                        }
                        column.Reset();
                        if (separator == std::string_view::npos) break;
                        columns.remove_prefix(separator + 1);
                    }
                }
                return true;
            } catch (const std::exception& e) {
                error = std::string(prefix) + e.what();
                return false;
            }
        }

    } // namespace

    bool Migrations::RepairForeignKeyViolations(sqlite::Connection& db, std::string& error) {
        try {
            std::vector<ForeignKeyViolation> violations = ListForeignKeyViolations(db);
            if (violations.empty()) return true;

            std::string backupName;
            auto backupPath = DatabaseFile(db);
            if (!backupPath.empty()) {
                const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                                        std::chrono::system_clock::now().time_since_epoch())
                                        .count();
                backupPath += ".bak-fk-" + std::to_string(now);
                try {
                    WriteBackup(db, backupPath);
                } catch (const std::exception& e) {
                    error = std::string("Could not back up the database before repairing it: ") + e.what();
                    return false;
                }
                backupName = backupPath.filename().string();
            }

            std::map<std::string, int> repairedByTable;
            sqlite::Transaction tx(db, sqlite::TransactionType::Immediate);
            // Enforcement is off here, so removing an orphan can orphan its own children.
            for (int pass = 0; pass < 8 && !violations.empty(); ++pass) {
                for (const auto& violation : violations) {
                    if (!RepairForeignKeyViolation(db, violation)) {
                        error = "Foreign-key violations in " + violation.table + " cannot be repaired automatically.";
                        return false;
                    }
                    ++repairedByTable[violation.table];
                }
                violations = ListForeignKeyViolations(db);
            }
            if (!violations.empty()) {
                error = "Foreign-key violations in " + violations.front().table + " remain after repair.";
                return false;
            }
            tx.Commit();

            for (const auto& [table, count] : repairedByTable) {
                std::cout << "[Database] Repaired " << count << " orphaned row(s) in " << table << ".\n";
            }
            if (!backupName.empty()) std::cout << "[Database] The unrepaired database was saved as " << backupName << ".\n";
            return true;
        } catch (const std::exception& e) {
            error = std::string("Foreign-key repair failed: ") + e.what();
            return false;
        }
    }

    bool Migrations::HasAnyUserTable(sqlite::Connection& db) {
        if (!db.IsOpen()) return false;
        sqlite::Statement stmt(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%' LIMIT 1;");
        return stmt.Step();
    }

    bool Migrations::HasStatsTables(sqlite::Connection& db) {
        return db.TableExists("MatchPlayerStats") && db.TableExists("MatchLocalStats");
    }

    bool Migrations::HasSessionsTable(sqlite::Connection& db) {
        return db.TableExists("Sessions") && db.TableHasColumn("Matches", "session_id");
    }

    void Migrations::RepairArenaNames(sqlite::Connection& db) {
        static constexpr const char* kFlag = "arena_names_repaired_v1";
        sqlite::Transaction tx(db, sqlite::TransactionType::Immediate);
        bool ok = true;
        bool done = false;

        try {
            sqlite::Statement checkStmt(db, "SELECT 1 FROM Settings WHERE key = ?1;");
            checkStmt.Bind(1, kFlag);
            done = checkStmt.Step();
        } catch (...) {
            ok = false;
        }

        std::vector<std::pair<int64_t, std::string>> updates;
        if (ok && !done) {
            try {
                sqlite::Statement stmt(db, "SELECT id, arena FROM Matches WHERE arena IS NOT NULL;");
                while (stmt.Step()) {
                    const std::string stored = stmt.Get<std::string>(1);
                    std::string repaired = ArenaNames::RepairStoredName(stored);
                    if (repaired != stored) {
                        updates.emplace_back(stmt.Get<int64_t>(0), std::move(repaired));
                    }
                }
            } catch (...) {
                ok = false;
            }
        }

        if (ok && !done) {
            try {
                sqlite::Statement updateStmt(db, "UPDATE Matches SET arena = ?1 WHERE id = ?2;");
                for (const auto& [id, arena] : updates) {
                    updateStmt.Bind(1, arena);
                    updateStmt.Bind(2, id);
                    updateStmt.Execute();
                }
                sqlite::Statement flagStmt(db, "INSERT OR REPLACE INTO Settings (key, value) VALUES (?1, '1');");
                flagStmt.Bind(1, kFlag);
                flagStmt.Execute();
            } catch (...) {
                ok = false;
            }
        }

        if (ok) {
            tx.Commit();
            if (!updates.empty()) {
                std::cout << "[Database] Corrected map names on " << updates.size() << " saved matches.\n";
            }
        } else {
            tx.Rollback();
            std::cerr << "[Database] Map name repair failed.\n";
        }
    }

    int Migrations::LatestVersion() {
        return kMigrations.empty() ? 0 : kMigrations.back().version;
    }

    bool Migrations::BackupBeforeUpgrade(sqlite::Connection& db, int oldVersion, std::string& error) {
        if (oldVersion >= LatestVersion()) return true;
        auto path = DatabaseFile(db);
        if (path.empty()) return true;
        const auto prefix = path.filename().native() + L".bak-v";
        path += ".bak-v" + std::to_string(oldVersion);
        try {
            if (!HasAnyUserTable(db)) return true;
            WriteBackup(db, path);
        } catch (const std::exception& e) {
            error = std::string("Could not back up the database before upgrading. No upgrade was attempted. "
                                "Check free space and write access, then restart OmniStats. ") +
                    e.what();
            return false;
        }
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(path.parent_path(), ec)) {
            const auto name = entry.path().filename();
            const auto& file = name.native();
            if (entry.path() == path || !file.starts_with(prefix) || file.size() == prefix.size() ||
                file.find_first_not_of(L"0123456789", prefix.size()) != std::wstring::npos)
                continue;
            if (fs::is_regular_file(entry.symlink_status(ec))) fs::remove(entry.path(), ec);
        }
        return true;
    }

    bool Migrations::Migrate(sqlite::Connection& db, int currentVersion, std::string& error) {
        int version = currentVersion;
        const auto stopped = [&](const std::string& reason) {
            error = "The database upgrade stopped at schema version " + std::to_string(version) +
                    ": " + reason + ". Close other programs using the database, check available disk space, "
                                    "and restart OmniStats. If it still fails, keep the database and its backup and contact support.";
            return false;
        };
        try {
            // A failed multi-step upgrade must still open in the previously installed client.
            sqlite::Transaction tx(db, sqlite::TransactionType::Immediate);
            for (const auto& migration : kMigrations) {
                if (migration.version <= currentVersion) continue;
                version = migration.version;
                if (migration.sql && migration.sql[0] != '\0') db.Execute(migration.sql);
                if (migration.apply && !migration.apply(db, error)) return stopped(error);
                db.SetUserVersion(version);
            }
            if (!ValidateLatestSchema(db, error)) return false;
            if (currentVersion >= 14) RepairEstimatedOpenings(db);
            tx.Commit();
            return true;
        } catch (const sqlite::SqliteError& e) {
            return stopped(e.Message());
        } catch (const std::exception& e) {
            return stopped(e.what());
        }
    }

} // namespace database::repository
