#include "MatchRepository.hpp"
#include "MatchRatingAttributions.hpp"
#include "core/config/Config.hpp"
#include "core/game/MatchAnalytics.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "database/PendingMatchWrite.hpp"
#include "database/repository/HistoryRepository.hpp"
#include "database/repository/SessionRepository.hpp"
#include "database/sqlite/Statement.hpp"
#include "database/sqlite/Transaction.hpp"
#include <algorithm>
#include <map>
#include <set>
#include <iostream>
#include <nlohmann/json.hpp>
#include <utility>

namespace database::repository {

    bool MatchRepository::UpsertMatchStats(sqlite::Connection& db, int64_t matchId, const MatchSaveSnapshot& snapshot) {
        const char* sqlPlayerStats = R"(
        INSERT INTO MatchPlayerStats (
            match_id, primary_id, score, goals, assists, saves, shots, demos,
            touches, car_touches, max_goal_speed, fastest_goal_time
        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT(match_id, primary_id) DO UPDATE SET
            score = excluded.score,
            goals = excluded.goals,
            assists = excluded.assists,
            saves = excluded.saves,
            shots = excluded.shots,
            demos = excluded.demos,
            touches = excluded.touches,
            car_touches = excluded.car_touches,
            max_goal_speed = excluded.max_goal_speed,
            fastest_goal_time = excluded.fastest_goal_time;
    )";

        try {
            sqlite::Statement stmtPlayerStats(db, sqlPlayerStats);
            for (const auto& [id, p] : snapshot.roster) {
                const std::string& primaryId = p.primaryId.empty() ? id : p.primaryId;
                if (primaryId.empty()) continue;

                stmtPlayerStats.Reset();
                stmtPlayerStats.Bind(1, matchId);
                stmtPlayerStats.Bind(2, primaryId);
                if (p.score >= 0)
                    stmtPlayerStats.Bind(3, p.score);
                else
                    stmtPlayerStats.BindNull(3);
                stmtPlayerStats.Bind(4, p.goals);
                stmtPlayerStats.Bind(5, p.assists);
                stmtPlayerStats.Bind(6, p.saves);
                stmtPlayerStats.Bind(7, p.shots);
                stmtPlayerStats.Bind(8, p.demos);
                if (p.touches.has_value())
                    stmtPlayerStats.Bind(9, *p.touches);
                else
                    stmtPlayerStats.BindNull(9);
                if (p.carTouches.has_value())
                    stmtPlayerStats.Bind(10, *p.carTouches);
                else
                    stmtPlayerStats.BindNull(10);
                if (p.maxGoalSpeed > 0.0f)
                    stmtPlayerStats.Bind(11, p.maxGoalSpeed);
                else
                    stmtPlayerStats.BindNull(11);
                if (p.fastestGoalTime > 0.0f)
                    stmtPlayerStats.Bind(12, p.fastestGoalTime);
                else
                    stmtPlayerStats.BindNull(12);

                stmtPlayerStats.Execute();
            }
        } catch (const std::exception& e) {
            std::cerr << "[Database] Failed to upsert MatchPlayerStats: " << e.what() << "\n";
            return false;
        }

        const char* sqlLocalStats = R"(
        INSERT INTO MatchLocalStats (
            match_id, boost_collected, demoed, crossbars, hardest_crossbar,
            max_ball_speed, own_goals, duration_seconds, overtime_seconds, stats_version
        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, 1)
        ON CONFLICT(match_id) DO UPDATE SET
            boost_collected = excluded.boost_collected,
            demoed = excluded.demoed,
            crossbars = excluded.crossbars,
            hardest_crossbar = excluded.hardest_crossbar,
            max_ball_speed = excluded.max_ball_speed,
            own_goals = excluded.own_goals,
            duration_seconds = excluded.duration_seconds,
            overtime_seconds = excluded.overtime_seconds,
            stats_version = excluded.stats_version;
    )";

        try {
            sqlite::Statement stmtLocalStats(db, sqlLocalStats);
            const auto& local = snapshot.localStats;
            stmtLocalStats.Bind(1, matchId);
            stmtLocalStats.Bind(2, local.boostPickedUpSelf);
            stmtLocalStats.Bind(3, local.demoedSelf);
            stmtLocalStats.Bind(4, local.crossbarsSelf);
            if (local.maxImpactForceSelf > 0.0f)
                stmtLocalStats.Bind(5, local.maxImpactForceSelf);
            else
                stmtLocalStats.BindNull(5);
            if (local.maxBallSpeedSelf > 0.0f)
                stmtLocalStats.Bind(6, local.maxBallSpeedSelf);
            else
                stmtLocalStats.BindNull(6);
            stmtLocalStats.Bind(7, local.ownGoalsSelf);
            if (snapshot.durationSeconds > 0.0f) {
                stmtLocalStats.Bind(8, snapshot.durationSeconds);
                stmtLocalStats.Bind(9, (std::max)(0.0f, snapshot.overtimeSeconds));
            } else {
                stmtLocalStats.BindNull(8);
                stmtLocalStats.BindNull(9);
            }

            stmtLocalStats.Execute();
            return true;
        } catch (const std::exception& e) {
            std::cerr << "[Database] Failed to upsert MatchLocalStats: " << e.what() << "\n";
            return false;
        }
    }

    bool MatchRepository::InsertMatchEvents(sqlite::Connection& db, int64_t matchId, const MatchSaveSnapshot& snapshot) {
        if (snapshot.events.empty()) return true;

        const char* sql = R"(
        INSERT OR IGNORE INTO MatchEvents
          (match_id, match_guid, event_type, observed_at_ms, match_clock_seconds,
           actor_id, actor_name, secondary_id, secondary_name, team,
           value, ball_speed, source, event_key)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);
    )";

        try {
            sqlite::Statement stmt(db, sql);
            size_t count = 0;
            for (const auto& event : snapshot.events) {
                if (++count > 512) break;
                stmt.Reset();
                stmt.Bind(1, matchId);
                stmt.Bind(2, snapshot.matchGuid);
                stmt.Bind(3, event.type);
                stmt.Bind(4, event.observedAtUnixMs);
                if (event.matchClockSeconds)
                    stmt.Bind(5, *event.matchClockSeconds);
                else
                    stmt.BindNull(5);
                stmt.Bind(6, event.actorId);
                stmt.Bind(7, event.actorName);
                stmt.Bind(8, event.secondaryId);
                stmt.Bind(9, event.secondaryName);
                if (event.team)
                    stmt.Bind(10, *event.team);
                else
                    stmt.BindNull(10);
                if (event.value)
                    stmt.Bind(11, *event.value);
                else
                    stmt.BindNull(11);
                if (event.ballSpeed)
                    stmt.Bind(12, *event.ballSpeed);
                else
                    stmt.BindNull(12);
                stmt.Bind(13, event.source);
                if (!event.eventKey.empty())
                    stmt.Bind(14, event.eventKey);
                else
                    stmt.BindNull(14);

                stmt.Execute();
            }
            return true;
        } catch (const std::exception& e) {
            std::cerr << "[Database] Failed to insert MatchEvents: " << e.what() << "\n";
            return false;
        }
    }

    bool MatchRepository::UpsertMatchAnalytics(sqlite::Connection& db, int64_t matchId, const MatchSaveSnapshot& snapshot) {
        if (!snapshot.analytics.has_value() || snapshot.analytics->Empty()) {
            return true;
        }
        const char* sql = R"(
        INSERT OR REPLACE INTO MatchAnalytics (match_id, format_version, data)
        VALUES (?, ?, ?);
    )";

        try {
            sqlite::Statement stmt(db, sql);
            const std::string text = MatchAnalyticsToJson(*snapshot.analytics).dump();
            stmt.Bind(1, matchId);
            stmt.Bind(2, snapshot.analytics->formatVersion);
            stmt.Bind(3, text);
            stmt.Execute();
            return true;
        } catch (const std::exception& e) {
            std::cerr << "[Database] Failed to upsert MatchAnalytics row: " << e.what() << "\n";
            return false;
        }
    }

    namespace {
        void EraseMatchRows(sqlite::Connection& db, int64_t matchId) {
            for (const char* sql : {"DELETE FROM MatchEvents WHERE match_id = ?;",
                                    "DELETE FROM MatchPlayerStats WHERE match_id = ?;",
                                    "DELETE FROM MatchLocalStats WHERE match_id = ?;",
                                    "DELETE FROM MatchAnalytics WHERE match_id = ?;",
                                    "DELETE FROM MatchPlayers WHERE match_id = ?;",
                                    "DELETE FROM Matches WHERE id = ?;"}) {
                sqlite::Statement stmt(db, sql);
                stmt.Bind(1, matchId);
                stmt.Execute();
            }
        }
    }

    bool MatchRepository::DeleteMatch(sqlite::Connection& db, int64_t matchId) {
        if (!db.IsOpen() || matchId <= 0) return false;
        try {
            sqlite::Transaction tx(db, sqlite::TransactionType::Immediate);
            std::string generation, guid, account;
            int64_t sessionId = 0;
            bool win = false, pending = false, everyMatchSaved = false;
            {
                sqlite::Statement match(db, R"(
                    SELECT COALESCE(m.rating_generation, ''), COALESCE(m.match_guid, ''), COALESCE(m.session_id, 0),
                           COALESCE(m.win, 0), COALESCE(m.result_pending, 0), COALESCE(s.account, ''),
                           s.wins + s.losses = (SELECT COUNT(*) FROM Matches other
                                                WHERE other.session_id = s.id AND COALESCE(other.result_pending, 0) = 0)
                    FROM Matches m LEFT JOIN Sessions s ON s.id = m.session_id WHERE m.id = ?1;
                )");
                match.Bind(1, matchId);
                if (!match.Step()) return false;
                generation = match.Get<std::string>(0);
                guid = match.Get<std::string>(1);
                sessionId = match.Get<int64_t>(2);
                win = match.Get<bool>(3);
                pending = match.Get<bool>(4);
                account = match.Get<std::string>(5);
                everyMatchSaved = match.Get<bool>(6);
            }
            EraseMatchRows(db, matchId);
            sqlite::Statement unlink(db, "UPDATE Settings SET value = '1' WHERE key = 'local_match_recorded' AND value = 'id:' || ?1;");
            unlink.Bind(1, matchId);
            unlink.Execute();
            if (!SessionRepository::ResolveRatingMember(db, generation, guid, matchId, std::nullopt, false)) return false;
            if (sessionId > 0) {
                sqlite::Statement remaining(db, "SELECT COUNT(*) FROM Matches WHERE session_id = ?1;");
                remaining.Bind(1, sessionId);
                const bool empty = remaining.Step() && remaining.Get<int>(0) == 0;
                remaining.Reset();
                if (empty && everyMatchSaved) {
                    sqlite::Statement session(db, "DELETE FROM Sessions WHERE id = ?1;");
                    session.Bind(1, sessionId);
                    session.Execute();
                } else if (everyMatchSaved) {
                    if (!SessionRepository::RecomputeBackfillSession(db, sessionId, account)) return false;
                } else if (!pending) {
                    sqlite::Statement session(db, win ? "UPDATE Sessions SET wins = MAX(0, wins - 1) WHERE id = ?1;"
                                                      : "UPDATE Sessions SET losses = MAX(0, losses - 1) WHERE id = ?1;");
                    session.Bind(1, sessionId);
                    session.Execute();
                    SessionRepository::RefreshMixedRating(db, sessionId);
                }
            }
            tx.Commit();
            return true;
        } catch (const std::exception& e) {
            std::cerr << "[Database] Failed to delete match " << matchId << ": " << e.what() << "\n";
            return false;
        }
    }

    void MatchRepository::WriteStatus::BeforeCommit(sqlite::Connection& db, int64_t matchId) {
        if (matchId && firstResult) {
            sqlite::Statement record(db, "INSERT OR IGNORE INTO Settings (key, value) VALUES ('local_match_recorded', 'id:' || ?1);");
            record.Bind(1, matchId);
            record.Execute();
        }
        if (journaled) PendingMatchWrite::Acknowledge(db);
        confirmedMatchId = matchId;
    }

    bool MatchRepository::SetPendingResult(sqlite::Connection& db, int64_t matchId, const std::string& account, bool won,
                                           WriteStatus* status) {
        if (!db.IsOpen() || matchId <= 0) return false;
        try {
            sqlite::Transaction tx(db, sqlite::TransactionType::Immediate);
            std::string generation, guid;
            int64_t sessionId = 0;
            {
                sqlite::Statement match(db, R"(
                    SELECT rating_generation, match_guid, session_id
                    FROM Matches WHERE id = ?1 AND COALESCE(result_pending, 0) = 1
                      AND EXISTS (SELECT 1 FROM MatchPlayers p WHERE p.match_id = ?1 AND p.primary_id = ?2
                                  AND COALESCE(p.is_opponent, 0) = 0)
                      AND ?2 = COALESCE(rating_owner, (SELECT primary_id FROM MatchPlayers WHERE match_id = ?1 ORDER BY id LIMIT 1));
                )");
                match.Bind(1, matchId);
                match.Bind(2, account);
                if (!match.Step()) return false;
                generation = match.Get<std::string>(0);
                guid = match.Get<std::string>(1);
                sessionId = match.Get<int64_t>(2);
            }
            if (generation.empty()) {
                // Old builds stored the rating from before the match, which would read as no change once it's settled.
                const auto estimate = HistoryRepository::EstimateStuckRating(db, account, matchId, won);
                sqlite::Statement rating(db, "UPDATE MatchPlayers SET mmr = ?1, mmr_estimated = 1 WHERE match_id = ?2 AND primary_id = ?3;");
                rating.Bind(1, estimate);
                rating.Bind(2, matchId);
                rating.Bind(3, account);
                rating.Execute();
            }
            sqlite::Statement result(db, "UPDATE Matches SET win = ?1, result_pending = 0 WHERE id = ?2;");
            result.Bind(1, won ? 1 : 0);
            result.Bind(2, matchId);
            result.Execute();
            sqlite::Statement outcome(db, R"(
                UPDATE MatchRatingAttributions SET pending_outcome_json = NULL
                WHERE player_row_id IN (SELECT id FROM MatchPlayers WHERE match_id = ?1);
            )");
            outcome.Bind(1, matchId);
            outcome.Execute();
            const bool counted = generation.empty()
                                     ? sessionId <= 0 || SessionRepository::CountLegacyResult(db, sessionId, account, matchId, won)
                                     : SessionRepository::ResolveRatingMember(db, generation, guid, matchId, won, false);
            if (!counted) {
                if (status) status->retry = true;
                return false;
            }
            if (status) status->BeforeCommit(db, matchId);
            tx.Commit();
            return true;
        } catch (const std::exception& e) {
            if (status) status->retry = dynamic_cast<const sqlite::SqliteError*>(&e) != nullptr;
            std::cerr << "[Database] Failed to set the result of match " << matchId << ": " << e.what() << "\n";
            return false;
        }
    }

    MatchRepository::SaveOutcome MatchRepository::ResolvePendingMatch(sqlite::Connection& db, int64_t matchId,
                                                                      const MatchSaveSnapshot& snapshot, WriteStatus* status) {
        const bool validResult =
            snapshot.validResult &&
            (snapshot.myTeam == 0 || snapshot.myTeam == 1) &&
            (snapshot.winnerTeam == 0 || snapshot.winnerTeam == 1);

        if (!validResult) {
            try {
                sqlite::Transaction tx(db, sqlite::TransactionType::Immediate);
                sqlite::Statement generation(db, "SELECT rating_generation, COALESCE(session_id, 0) FROM Matches WHERE id = ?1;");
                generation.Bind(1, matchId);
                const auto token = generation.Step() ? generation.Get<std::string>(0) : std::string{};
                const auto sessionId = generation.Get<int64_t>(1);
                generation.Reset();
                EraseMatchRows(db, matchId);
                if (!SessionRepository::ResolveRatingMember(db, token, snapshot.matchGuid, matchId, std::nullopt, false))
                    return SaveOutcome::Failed;
                SessionRepository::RefreshMixedRating(db, sessionId);
                if (status) status->BeforeCommit(db, 0);
                tx.Commit();
                std::cout << "[Database] Removed pending match voided on confirmation. ID: " << matchId
                          << (snapshot.voidReason.empty() ? "" : ", reason=" + snapshot.voidReason) << "\n";
                return SaveOutcome::Removed;
            } catch (const std::exception& e) {
                std::cerr << "[Database] Failed to remove voided pending match: " << e.what() << "\n";
            }
            return SaveOutcome::Failed;
        }

        const bool win = snapshot.winnerTeam == snapshot.myTeam;
        const int ourScore = snapshot.myTeam == 1 ? snapshot.score[1] : snapshot.score[0];
        const int theirScore = snapshot.myTeam == 1 ? snapshot.score[0] : snapshot.score[1];

        try {
            sqlite::Transaction tx(db, sqlite::TransactionType::Immediate);
            const char* sql = "UPDATE Matches SET win = ?, our_score = ?, their_score = ?, result_pending = 0 "
                              "WHERE id = ? AND result_pending = 1 RETURNING rating_generation, session_id;";
            sqlite::Statement stmt(db, sql);
            stmt.Bind(1, win ? 1 : 0);
            stmt.Bind(2, ourScore);
            stmt.Bind(3, theirScore);
            stmt.Bind(4, matchId);
            if (!stmt.Step()) return SaveOutcome::Skipped;
            const auto generation = stmt.Get<std::string>(0);
            const auto sessionId = stmt.Get<int64_t>(1);
            stmt.Reset();
            if (!UpsertMatchStats(db, matchId, snapshot) ||
                !InsertMatchEvents(db, matchId, snapshot) ||
                !UpsertMatchAnalytics(db, matchId, snapshot))
                return SaveOutcome::Failed;

            if (!generation.empty()) {
                sqlite::Statement clear(db, R"(
                    UPDATE MatchRatingAttributions SET pending_outcome_json = NULL
                    WHERE player_row_id IN (SELECT id FROM MatchPlayers WHERE match_id = ?1);
                )");
                clear.Bind(1, matchId);
                clear.Execute();
                if (!SessionRepository::ResolveRatingMember(db, generation, snapshot.matchGuid, matchId, win, false))
                    return SaveOutcome::Failed;
            } else if (sessionId > 0 && !SessionRepository::CountLegacyResult(db, sessionId, snapshot.myPrimaryId, matchId, win)) {
                return SaveOutcome::Failed;
            }
            if (status) status->BeforeCommit(db, matchId);
            tx.Commit();
            std::cout << "Pending match confirmed in database. ID: " << matchId
                      << " Result: " << (win ? "win" : "loss") << "\n";
            return SaveOutcome::Confirmed;
        } catch (const std::exception& e) {
            std::cerr << "[Database] Failed to confirm pending match: " << e.what() << "\n";
        }
        return SaveOutcome::Failed;
    }

    MatchRepository::SaveOutcome MatchRepository::SaveMatch(sqlite::Connection& db, const MatchSaveSnapshot& snapshot,
                                                            WriteStatus* status) {
        if (!db.IsOpen()) return SaveOutcome::Failed;
        if (snapshot.arenaName.empty()) return SaveOutcome::Skipped;

        int64_t pendingMatchId = 0;
        if (!snapshot.matchGuid.empty()) {
            try {
                const char* duplicateSql =
                    "SELECT id, COALESCE(result_pending, 0) FROM Matches "
                    "WHERE match_guid = ? ORDER BY id DESC LIMIT 1;";
                sqlite::Statement duplicateCheck(db, duplicateSql);
                duplicateCheck.Bind(1, snapshot.matchGuid);
                bool alreadySaved = false;
                if (duplicateCheck.Step()) {
                    alreadySaved = true;
                    if (duplicateCheck.Get<int>(1) != 0) {
                        pendingMatchId = duplicateCheck.Get<int64_t>(0);
                    }
                }
                if (alreadySaved && (pendingMatchId == 0 || snapshot.resultPending)) {
                    std::cout << "[Database] Skipping duplicate match GUID.\n";
                    return SaveOutcome::Skipped;
                }
            } catch (const sqlite::SqliteError& e) {
                std::cerr << "[Database] Failed to check match identity: " << e.what() << "\n";
                return SaveOutcome::Failed;
            }
        }

        if (pendingMatchId != 0) {
            return ResolvePendingMatch(db, pendingMatchId, snapshot, status);
        }

        if (!snapshot.validResult) {
            std::cout << "[Database] Skipping void match"
                      << (snapshot.voidReason.empty() ? "" : ": " + snapshot.voidReason) << "\n";
            return SaveOutcome::Skipped;
        }

        if (snapshot.myTeam != 0 && snapshot.myTeam != 1) return SaveOutcome::Skipped;
        if (snapshot.winnerTeam != 0 && snapshot.winnerTeam != 1) return SaveOutcome::Skipped;

        const bool win = (snapshot.winnerTeam == snapshot.myTeam);
        const int ourScore = snapshot.myTeam == 1 ? snapshot.score[1] : snapshot.score[0];
        const int theirScore = snapshot.myTeam == 1 ? snapshot.score[0] : snapshot.score[1];

        if (!PlaylistMetadata::HasAuthoritativeId(snapshot.playlistId)) {
            std::cout << "[Database] Skipping match without a playlist ID.\n";
            return SaveOutcome::Skipped;
        }
        const auto* playlist = PlaylistMetadata::Find(snapshot.playlistId);
        const char* gamemode = playlist ? playlist->storageMode : "unknown";
        const std::string mmrKey = playlist ? playlist->mmrKey : "";

        try {
            sqlite::Transaction tx(db, sqlite::TransactionType::Immediate);
            const char* sqlMatches =
                "INSERT INTO Matches (arena, our_score, their_score, win, match_guid, playlist_id, gamemode, player_count, timestamp, result_pending, "
                "rating_generation, rating_owner, rating_order) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, ?, COALESCE(strftime('%Y-%m-%d %H:%M:%f', NULLIF(?, 0) / 1000.0, 'unixepoch'), CURRENT_TIMESTAMP), ?, ?, ?, ?);";

            sqlite::Statement stmtMatches(db, sqlMatches);
            stmtMatches.Bind(1, snapshot.arenaName);
            stmtMatches.Bind(2, ourScore);
            stmtMatches.Bind(3, theirScore);
            if (!snapshot.resultPending) stmtMatches.Bind(4, win ? 1 : 0);
            stmtMatches.Bind(5, snapshot.matchGuid);
            stmtMatches.Bind(6, snapshot.playlistId);
            stmtMatches.Bind(7, gamemode);
            stmtMatches.Bind(8, 0);
            stmtMatches.Bind(9, snapshot.endedAtUnixMs);
            stmtMatches.Bind(10, snapshot.resultPending ? 1 : 0);
            const auto& capture = snapshot.ratingCapture;
            if (capture) {
                stmtMatches.Bind(11, capture->generation);
                if (!snapshot.myPrimaryId.empty()) stmtMatches.Bind(12, snapshot.myPrimaryId);
                stmtMatches.Bind(13, capture->order);
            }

            stmtMatches.Execute();
            const int64_t matchId = db.LastInsertRowId();

            const char* sqlPlayers = "INSERT INTO MatchPlayers (match_id, primary_id, name, team, mmr, mmr_estimated, is_opponent) VALUES (?, ?, ?, ?, ?, ?, ?);";
            sqlite::Statement stmtPlayers(db, sqlPlayers);
            std::optional<MatchRatingAttributions> attributions;
            if (capture && !snapshot.matchGuid.empty() && !mmrKey.empty()) attributions.emplace(db);

            auto insertPlayerRow = [&](const PlayerData& p) {
                const bool isOpponent = (p.team != snapshot.myTeam);
                stmtPlayers.Reset();
                stmtPlayers.Bind(1, matchId);
                stmtPlayers.Bind(2, p.primaryId);
                stmtPlayers.Bind(3, p.name);
                stmtPlayers.Bind(4, p.team);
                const bool local = !snapshot.myPrimaryId.empty() && p.primaryId == snapshot.myPrimaryId;
                // Without a rating key the roster value belongs to another playlist, so it is no rating for this match.
                int mmrVal = mmrKey.empty() && local ? 0 : p.mmr;
                const auto playlistMmr = p.playlists.find(mmrKey);
                if (!mmrKey.empty() && playlistMmr != p.playlists.end()) mmrVal = playlistMmr->second;
                stmtPlayers.Bind(5, mmrVal);
                const bool mmrEstimated = snapshot.localMmrNeedsReconciliation && local;
                stmtPlayers.Bind(6, mmrEstimated ? 1 : 0);
                stmtPlayers.Bind(7, isOpponent ? 1 : 0);
                stmtPlayers.Execute();

                if (!attributions) return;
                MatchRatingAttribution row = local && snapshot.localRating
                                                 ? *snapshot.localRating
                                                 : MatchRatingAttribution{.ratingKey = mmrKey};
                if (local && !snapshot.localRating) {
                    row.segment = capture->generation + ":" + std::to_string(capture->order);
                    row.ordinal = 1;
                    row.coverage = RatingCoverage::Open;
                }
                // A rank looked up before capture is pre-match context, never an observed boundary.
                if (playlistMmr != p.playlists.end() && playlistMmr->second > 0 &&
                    p.rankReceivedAtMs > 0 && !p.rankVerificationSource.empty()) {
                    RatingEvidence evidence{.source = p.rankVerificationSource, .receivedAtMs = p.rankReceivedAtMs};
                    if (const auto count = p.playlistMatches.find(mmrKey); count != p.playlistMatches.end() && count->second >= 0) {
                        evidence.count = count->second;
                    }
                    if (row.pre.state == RatingSideState::Observed) {
                        row.pre.evidence->rosterMmr = playlistMmr->second;
                        row.pre.evidence->rosterReceivedAtMs = p.rankReceivedAtMs;
                    } else {
                        RatingSide sample{.state = RatingSideState::Estimated, .mmr = playlistMmr->second, .evidence = std::move(evidence)};
                        if (row.pre.state == RatingSideState::Estimated) sample.SetEstimatedMmr(row.pre.mmr.value());
                        row.pre = std::move(sample);
                    }
                }
                attributions->Insert(db.LastInsertRowId(), row);
            };

            if (!snapshot.myPrimaryId.empty()) {
                const auto selfIt = snapshot.roster.find(snapshot.myPrimaryId);
                if (selfIt != snapshot.roster.end()) {
                    insertPlayerRow(selfIt->second);
                }
            }
            for (const auto& [id, p] : snapshot.roster) {
                if (!snapshot.myPrimaryId.empty() && id == snapshot.myPrimaryId) continue;
                insertPlayerRow(p);
            }

            if (!UpsertMatchStats(db, matchId, snapshot) ||
                !InsertMatchEvents(db, matchId, snapshot) ||
                !UpsertMatchAnalytics(db, matchId, snapshot)) {
                tx.Rollback();
                return SaveOutcome::Failed;
            }

            if (status) status->BeforeCommit(db, snapshot.resultPending ? 0 : matchId);
            tx.Commit();
            std::cout << "Match saved to database. ID: " << matchId << " Gamemode: " << gamemode << "\n";
            return SaveOutcome::Inserted;
        } catch (const std::exception& e) {
            std::cerr << "Failed to save match: " << e.what() << "\n";
            return SaveOutcome::Failed;
        }
    }

    bool MatchRepository::ApplyRatingSpan(sqlite::Connection& db, std::span<const MatchRatingWrite> span, WriteStatus* status) {
        if (span.empty()) return false;
        struct Row {
            int64_t matchId;
            int64_t playerId;
            MatchRatingAttribution facts;
            bool changed;
            std::optional<bool> confirm;
            int64_t sessionId;
        };
        const auto sameBoundary = [](const RatingSide& a, const RatingSide& b) {
            if (a.state != RatingSideState::Observed || b.state != RatingSideState::Observed) return true;
            return a.mmr == b.mmr && a.evidence->count == b.evidence->count &&
                   a.evidence->source == b.evidence->source && a.evidence->scope == b.evidence->scope &&
                   a.evidence->receivedAtMs == b.evidence->receivedAtMs &&
                   a.evidence->effectiveFromMs == b.evidence->effectiveFromMs &&
                   a.evidence->effectiveToMs == b.evidence->effectiveToMs;
        };
        try {
            sqlite::Transaction tx(db, sqlite::TransactionType::Immediate);
            sqlite::Statement match(db, R"(
                SELECT m.id, p.id, m.result_pending, m.win, COALESCE(m.session_id, 0)
                FROM Matches m JOIN MatchPlayers p ON p.match_id = m.id AND p.primary_id = m.rating_owner
                WHERE m.match_guid = ?1 AND m.rating_owner = ?2 AND m.rating_generation = ?3 AND m.rating_order = ?4;
            )");
            std::vector<Row> rows;
            rows.reserve(span.size());
            std::map<std::pair<std::string_view, int64_t>, size_t> changedSlots;
            for (const auto& write : span) {
                match.Reset();
                match.Bind(1, write.matchGuid);
                match.Bind(2, write.account);
                match.Bind(3, write.capture.generation);
                match.Bind(4, write.capture.order);
                if (!match.Step()) return false;
                const auto matchId = match.Get<int64_t>(0);
                const auto playerId = match.Get<int64_t>(1);
                const bool pending = match.Get<bool>(2);
                const auto win = match.Get<std::optional<bool>>(3);
                const auto sessionId = match.Get<int64_t>(4);
                if (match.Step() || (write.confirmedWin && !pending && write.confirmedWin != win)) return false;

                auto old = MatchRatingAttributions::Read(db, playerId);
                auto next = write.attribution;
                if (!old || !old->segment || !next.segment || !next.ordinal || !next.coverage ||
                    next.ratingKey != old->ratingKey ||
                    (next.pre.state == RatingSideState::Observed && !next.pre.evidence) ||
                    (next.post.state == RatingSideState::Observed && !next.post.evidence)) return false;
                if (old->coverage == RatingCoverage::ClosedGap && next.coverage != old->coverage) return false;
                if (old->coverage == RatingCoverage::Covered &&
                    (next.coverage != old->coverage || next.segment != old->segment || next.ordinal != old->ordinal)) return false;
                if (old->post.state == RatingSideState::Observed &&
                    (next.post.state != RatingSideState::Observed || !sameBoundary(old->post, next.post))) return false;
                if (old->pre.state == RatingSideState::Observed &&
                    (next.pre.state != RatingSideState::Observed || !sameBoundary(old->pre, next.pre))) return false;
                if (pending && next.coverage == RatingCoverage::Covered && !write.confirmedWin) return false;
                if (pending && !write.confirmedWin)
                    next.pendingOutcomeJson = old->pendingOutcomeJson;
                else
                    next.pendingOutcomeJson.reset();
                if (next.pre.state == RatingSideState::Observed && old->pre.evidence) {
                    const auto& oldEvidence = *old->pre.evidence;
                    next.pre.evidence->rosterMmr = oldEvidence.rosterMmr;
                    next.pre.evidence->rosterReceivedAtMs = oldEvidence.rosterReceivedAtMs;
                    if (old->pre.state == RatingSideState::Estimated && oldEvidence.scope.empty() && !oldEvidence.rosterMmr) {
                        next.pre.evidence->rosterMmr = old->pre.mmr;
                        next.pre.evidence->rosterReceivedAtMs = oldEvidence.receivedAtMs;
                    }
                } else if (old->pre.state == RatingSideState::Estimated && old->pre.evidence &&
                           (next.pre.state == RatingSideState::Estimated || next.coverage != RatingCoverage::Covered)) {
                    auto sample = old->pre;
                    if (next.pre.state == RatingSideState::Estimated) sample.SetEstimatedMmr(next.pre.mmr.value());
                    next.pre = std::move(sample);
                }
                if (!changedSlots.emplace(std::pair{std::string_view(*write.attribution.segment), *next.ordinal}, rows.size()).second)
                    return false;
                const bool changed = *old != next;
                rows.push_back({matchId, playerId, std::move(next), changed, pending ? write.confirmedWin : std::nullopt, sessionId});
            }

            sqlite::Statement slot(db, "SELECT player_row_id FROM MatchRatingAttributions WHERE segment = ?1 AND ordinal = ?2;");
            const auto neighborAgrees = [&](const Row& row, int offset) {
                const auto& facts = row.facts;
                const auto ordinal = *facts.ordinal + offset;
                if (ordinal < 1) return true;
                const auto agrees = [&](const MatchRatingAttribution& neighbor) {
                    return offset < 0 ? sameBoundary(neighbor.post, facts.pre) : sameBoundary(facts.post, neighbor.pre);
                };
                const auto staged = changedSlots.find({*facts.segment, ordinal});
                if (staged != changedSlots.end()) return agrees(rows[staged->second].facts);
                slot.Reset();
                slot.Bind(1, *facts.segment);
                slot.Bind(2, ordinal);
                if (!slot.Step()) return true;
                const auto saved = MatchRatingAttributions::Read(db, slot.Get<int64_t>(0));
                return saved && agrees(*saved);
            };
            for (const auto& row : rows) {
                if (!neighborAgrees(row, -1) || !neighborAgrees(row, 1)) return false;
            }

            sqlite::Statement confirm(db, "UPDATE Matches SET win = ?1, result_pending = 0 WHERE id = ?2;");
            int64_t confirmed = 0;
            for (const auto& row : rows) {
                if (!row.confirm) continue;
                if (!confirmed) confirmed = row.matchId;
                confirm.Reset();
                confirm.Bind(1, *row.confirm ? 1 : 0);
                confirm.Bind(2, row.matchId);
                confirm.Execute();
            }
            MatchRatingAttributions attributions(db);
            bool changed = false;
            for (const auto& row : rows) {
                if (row.changed) attributions.Update(row.playerId, row.facts);
                changed = changed || row.changed || row.confirm.has_value();
            }
            for (size_t i = 0; i < rows.size(); ++i) {
                const auto& write = span[i];
                if (rows[i].confirm && !SessionRepository::ResolveRatingMember(db, write.capture.generation, write.matchGuid,
                                                                               rows[i].matchId, rows[i].confirm, write.restored)) {
                    if (status) status->retry = true;
                    return false;
                }
            }
            std::set<int64_t> sessions;
            for (const auto& row : rows) {
                if (row.changed && row.sessionId > 0) sessions.insert(row.sessionId);
            }
            for (const auto id : sessions)
                SessionRepository::RefreshMixedRating(db, id);
            if (changed && status) status->BeforeCommit(db, confirmed);
            tx.Commit();
            return changed;
        } catch (const std::exception& e) {
            if (status) status->retry = dynamic_cast<const sqlite::SqliteError*>(&e) != nullptr;
            std::cerr << "[Database] Failed to commit rating span: " << e.what() << "\n";
            return false;
        }
    }

    std::vector<RestorableRatingMatch> MatchRepository::LoadOpenRatingWork(sqlite::Connection& db) {
        std::vector<RestorableRatingMatch> rows;
        sqlite::Statement stmt(db, R"(
            SELECT m.match_guid, m.rating_generation, m.rating_order, m.rating_owner, p.id, p.name,
                   CAST(ROUND(unixepoch(m.timestamp, 'subsec') * 1000) AS INTEGER),
                   m.win, m.result_pending, p.team, m.our_score, m.their_score
            FROM MatchRatingAttributions r
            JOIN MatchPlayers p ON p.id = r.player_row_id
            JOIN Matches m ON m.id = p.match_id AND m.rating_owner = p.primary_id
            WHERE r.coverage = 0 AND m.rating_generation IS NOT NULL AND m.rating_order > 0
                  AND m.match_guid <> ''
            ORDER BY m.id;
        )");
        while (stmt.Step()) {
            auto row = MatchRatingAttributions::Read(db, stmt.Get<int64_t>(4));
            if (!row || !row->segment || row->ratingKey.empty()) continue;
            const bool pending = stmt.Get<bool>(8);
            auto win = stmt.Get<std::optional<bool>>(7);
            if (pending != row->pendingOutcomeJson.has_value() || pending == win.has_value()) continue;
            bool disappeared = false;
            bool finished = false;
            if (pending) {
                const auto outcome = nlohmann::json::parse(*row->pendingOutcomeJson, nullptr, false);
                if (!outcome.is_object() || !outcome.contains("v") || outcome["v"] != 1 ||
                    !outcome.contains("disappeared") || !outcome["disappeared"].is_boolean()) continue;
                disappeared = outcome["disappeared"].get<bool>();
                const auto finishedEntry = outcome.find("finished");
                finished = finishedEntry != outcome.end() && finishedEntry->is_boolean() && finishedEntry->get<bool>();
            }
            const int team = stmt.Get<int>(9);
            if (team != 0 && team != 1) continue;
            const auto atMs = stmt.Get<int64_t>(6);
            if (atMs <= 0) continue;
            std::array<int, 2> score;
            score[team] = stmt.Get<int>(10);
            score[1 - team] = stmt.Get<int>(11);
            rows.push_back({{{stmt.Get<std::string>(1), stmt.Get<int64_t>(2)}, stmt.Get<std::string>(0), stmt.Get<std::string>(3), std::move(*row), {}},
                            stmt.Get<std::string>(5),
                            atMs,
                            win,
                            team,
                            score,
                            disappeared,
                            finished});
        }
        return rows;
    }

} // namespace database::repository
