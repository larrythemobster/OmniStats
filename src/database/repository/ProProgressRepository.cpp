#include "ProProgressRepository.hpp"

#include "database/sqlite/Statement.hpp"
#include "database/sqlite/Transaction.hpp"

#include <algorithm>
#include <iostream>

namespace database::repository {

    namespace {
        using ProProgress::Challenge;
        using ProProgress::ChallengeStatus;

        constexpr const char* kChallengeColumns =
            "id,account,playlist_id,metric,target,baseline,baseline_matches,higher_is_better,game_count,status,"
            "source_finding,started_at,ended_at";

        Challenge ReadChallenge(const sqlite::Statement& stmt) {
            Challenge c;
            c.id = stmt.Get<int64_t>(0);
            c.account = stmt.Get<std::string>(1);
            c.playlistId = stmt.Get<int>(2);
            c.metric = stmt.Get<std::string>(3);
            c.target = stmt.Get<float>(4);
            c.baseline = stmt.Get<float>(5);
            c.baselineMatches = stmt.Get<int>(6);
            c.higherIsBetter = stmt.Get<bool>(7);
            c.games = stmt.Get<int>(8);
            c.status = static_cast<ChallengeStatus>(stmt.Get<int>(9));
            c.sourceFinding = stmt.Get<std::string>(10);
            c.startedAtUnix = stmt.Get<int64_t>(11);
            c.endedAtUnix = stmt.Get<std::optional<int64_t>>(12);
            return c;
        }

        void Log(const char* action, const std::exception& e) {
            std::cerr << "[Database] Pro progress: " << action << " failed: " << e.what() << "\n";
        }
    }

    bool ProProgressRepository::SaveCoachingReport(sqlite::Connection& db, const ProProgress::CoachingReport& report) {
        if (!db.IsOpen() || report.account.empty() || report.firstMatchId <= 0 || report.sessionMatches <= 0) return false;
        try {
            sqlite::Transaction tx(db, sqlite::TransactionType::Immediate);
            sqlite::Statement upsert(db, R"(
                INSERT INTO ProCoachingReports(account,playlist_id,first_match_id,last_match_at,session_matches,baseline_matches,saved_at,goal_shown_at)
                VALUES (?1,?2,?3,?4,?5,?6,?7,NULLIF(?8,0))
                ON CONFLICT(account,playlist_id,first_match_id) DO UPDATE SET
                    last_match_at=excluded.last_match_at, session_matches=excluded.session_matches,
                    baseline_matches=excluded.baseline_matches, saved_at=excluded.saved_at,
                    goal_shown_at=CASE WHEN goal_shown_at IS NOT NULL AND EXISTS (
                        SELECT 1 FROM ProCoachingFindings WHERE account=?1 AND playlist_id=?2 AND first_match_id=?3
                            AND finding_id=?9 AND practice=?10
                    ) THEN goal_shown_at ELSE excluded.goal_shown_at END;
            )");
            upsert.Bind(1, report.account);
            upsert.Bind(2, report.playlistId);
            upsert.Bind(3, report.firstMatchId);
            upsert.Bind(4, report.lastMatchAtUnix);
            upsert.Bind(5, report.sessionMatches);
            upsert.Bind(6, report.baselineMatches);
            upsert.Bind(7, report.savedAtUnix);
            const auto goal = std::ranges::find_if(report.findings, [](const auto& f) { return !f.practice.empty(); });
            if (goal != report.findings.end() && report.goalShownAtUnix > 0) {
                upsert.Bind(8, report.goalShownAtUnix);
                upsert.Bind(9, goal->id);
                upsert.Bind(10, goal->practice);
            }
            upsert.Execute();

            sqlite::Statement clear(db, "DELETE FROM ProCoachingFindings WHERE account=?1 AND playlist_id=?2 AND first_match_id=?3;");
            clear.Bind(1, report.account);
            clear.Bind(2, report.playlistId);
            clear.Bind(3, report.firstMatchId);
            clear.Execute();

            sqlite::Statement insert(db, R"(
                INSERT INTO ProCoachingFindings(account,playlist_id,first_match_id,finding_id,kind,severity,value,baseline,
                                                sample_matches,baseline_matches,practice)
                VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11);
            )");
            for (const auto& f : report.findings) {
                insert.Reset();
                insert.Bind(1, report.account);
                insert.Bind(2, report.playlistId);
                insert.Bind(3, report.firstMatchId);
                insert.Bind(4, f.id);
                insert.Bind(5, f.kind);
                insert.Bind(6, f.severity);
                insert.Bind(7, f.value);
                insert.Bind(8, f.baseline);
                insert.Bind(9, f.sampleMatches);
                insert.Bind(10, f.baselineMatches);
                insert.Bind(11, f.practice);
                insert.Execute();
            }
            tx.Commit();
            return true;
        } catch (const std::exception& e) {
            Log("saving a coaching report", e);
            return false;
        }
    }

    std::vector<ProProgress::CoachingReport> ProProgressRepository::ListCoachingReports(sqlite::Connection& db, const std::string& account,
                                                                                        int playlistId, int limit, int64_t sinceUnix) {
        std::vector<ProProgress::CoachingReport> out;
        if (!db.IsOpen() || limit <= 0) return out;
        try {
            sqlite::Statement reports(db, R"(
                SELECT first_match_id,last_match_at,session_matches,baseline_matches,saved_at,playlist_id,goal_shown_at FROM ProCoachingReports
                WHERE account=?1 AND (?2<0 OR playlist_id=?2) AND last_match_at>=?4
                ORDER BY last_match_at DESC, first_match_id DESC LIMIT ?3;
            )");
            reports.Bind(1, account);
            reports.Bind(2, playlistId);
            reports.Bind(3, limit);
            reports.Bind(4, sinceUnix);
            sqlite::Statement findings(db, R"(
                SELECT finding_id,kind,severity,value,baseline,sample_matches,baseline_matches,practice FROM ProCoachingFindings
                WHERE account=?1 AND playlist_id=?2 AND first_match_id=?3 ORDER BY rowid;
            )");
            while (reports.Step()) {
                auto& r = out.emplace_back();
                r.account = account;
                r.playlistId = reports.Get<int>(5);
                r.firstMatchId = reports.Get<int64_t>(0);
                r.lastMatchAtUnix = reports.Get<int64_t>(1);
                r.sessionMatches = reports.Get<int>(2);
                r.baselineMatches = reports.Get<int>(3);
                r.savedAtUnix = reports.Get<int64_t>(4);
                r.goalShownAtUnix = reports.Get<int64_t>(6);
                findings.Reset();
                findings.Bind(1, account);
                findings.Bind(2, r.playlistId);
                findings.Bind(3, r.firstMatchId);
                while (findings.Step())
                    r.findings.push_back({findings.Get<std::string>(0), findings.Get<int>(1), findings.Get<int>(2), findings.Get<float>(3),
                                          findings.Get<float>(4), findings.Get<int>(5), findings.Get<int>(6), findings.Get<std::string>(7)});
            }
        } catch (const std::exception& e) {
            Log("reading coaching reports", e);
            out.clear();
        }
        return out;
    }

    std::optional<int64_t> ProProgressRepository::StartChallenge(sqlite::Connection& db, const Challenge& c) {
        if (!db.IsOpen()) return std::nullopt;
        try {
            sqlite::Statement insert(db, R"(
                INSERT INTO ProChallenges(account,playlist_id,metric,target,baseline,baseline_matches,higher_is_better,game_count,
                                          status,source_finding,started_at)
                VALUES (?1,?2,?3,?4,?5,?6,?7,?8,0,?9,?10);
            )");
            insert.Bind(1, c.account);
            insert.Bind(2, c.playlistId);
            insert.Bind(3, c.metric);
            insert.Bind(4, c.target);
            insert.Bind(5, c.baseline);
            insert.Bind(6, c.baselineMatches);
            insert.Bind(7, c.higherIsBetter);
            insert.Bind(8, c.games);
            insert.Bind(9, c.sourceFinding);
            insert.Bind(10, c.startedAtUnix);
            insert.Execute();
            return db.LastInsertRowId();
        } catch (const std::exception& e) {
            Log("starting a challenge", e);
            return std::nullopt;
        }
    }

    std::optional<Challenge> ProProgressRepository::GetActiveChallenge(sqlite::Connection& db, const std::string& account) {
        if (!db.IsOpen()) return std::nullopt;
        try {
            sqlite::Statement stmt(db, std::string("SELECT ") + kChallengeColumns + " FROM ProChallenges WHERE account=?1 AND status=0;");
            stmt.Bind(1, account);
            if (stmt.Step()) return ReadChallenge(stmt);
        } catch (const std::exception& e) {
            Log("reading the active challenge", e);
        }
        return std::nullopt;
    }

    std::vector<Challenge> ProProgressRepository::ListChallenges(sqlite::Connection& db, const std::string& account, int limit,
                                                                 int64_t endedSince) {
        std::vector<Challenge> out;
        if (!db.IsOpen() || limit <= 0) return out;
        try {
            sqlite::Statement stmt(db, std::string("SELECT ") + kChallengeColumns +
                                           " FROM ProChallenges WHERE account=?1 AND (?3=0 OR ended_at>=?3)"
                                           " ORDER BY started_at DESC, id DESC LIMIT ?2;");
            stmt.Bind(1, account);
            stmt.Bind(2, limit);
            stmt.Bind(3, endedSince);
            while (stmt.Step())
                out.push_back(ReadChallenge(stmt));
        } catch (const std::exception& e) {
            Log("listing challenges", e);
            out.clear();
        }
        return out;
    }

    bool ProProgressRepository::RecordChallengeMatch(sqlite::Connection& db, const ProProgress::ChallengeMatch& match) {
        if (!db.IsOpen()) return false;
        try {
            sqlite::Statement insert(db, R"(
                INSERT OR IGNORE INTO ProChallengeMatches(challenge_id,match_id,value,met,recorded_at)
                SELECT c.id,?2,?3,?4,?5 FROM ProChallenges c
                WHERE c.id=?1 AND c.status=0
                  AND (SELECT COUNT(*) FROM ProChallengeMatches WHERE challenge_id=c.id) < c.game_count;
            )");
            insert.Bind(1, match.challengeId);
            insert.Bind(2, match.matchId);
            insert.Bind(3, match.value);
            insert.Bind(4, match.met);
            insert.Bind(5, match.recordedAtUnix);
            insert.Execute();
            return db.Changes() > 0;
        } catch (const std::exception& e) {
            Log("recording a challenge match", e);
            return false;
        }
    }

    std::vector<ProProgress::ChallengeMatch> ProProgressRepository::ListChallengeMatches(sqlite::Connection& db, int64_t challengeId) {
        std::vector<ProProgress::ChallengeMatch> out;
        if (!db.IsOpen()) return out;
        try {
            sqlite::Statement stmt(db, R"(
                SELECT match_id,value,met,recorded_at FROM ProChallengeMatches WHERE challenge_id=?1 ORDER BY recorded_at, match_id;
            )");
            stmt.Bind(1, challengeId);
            while (stmt.Step())
                out.push_back({challengeId, stmt.Get<int64_t>(0), stmt.Get<float>(1), stmt.Get<bool>(2), stmt.Get<int64_t>(3)});
        } catch (const std::exception& e) {
            Log("listing challenge matches", e);
            out.clear();
        }
        return out;
    }

    bool ProProgressRepository::FinishChallenge(sqlite::Connection& db, int64_t challengeId, ChallengeStatus status, int64_t endedAtUnix) {
        if (!db.IsOpen() || status == ChallengeStatus::Active) return false;
        try {
            sqlite::Statement stmt(db, "UPDATE ProChallenges SET status=?2, ended_at=?3 WHERE id=?1 AND status=0;");
            stmt.Bind(1, challengeId);
            stmt.Bind(2, static_cast<int>(status));
            stmt.Bind(3, endedAtUnix);
            stmt.Execute();
            return db.Changes() > 0;
        } catch (const std::exception& e) {
            Log("finishing a challenge", e);
            return false;
        }
    }

    bool ProProgressRepository::SetRankGoal(sqlite::Connection& db, const ProProgress::RankGoal& goal) {
        if (!db.IsOpen()) return false;
        try {
            sqlite::Statement stmt(db, R"(
                INSERT INTO ProRankGoals(account,playlist_id,target_tier,target_mmr,updated_at) VALUES (?1,?2,?3,?4,?5)
                ON CONFLICT(account,playlist_id) DO UPDATE SET
                    target_tier=excluded.target_tier, target_mmr=excluded.target_mmr, updated_at=excluded.updated_at;
            )");
            stmt.Bind(1, goal.account);
            stmt.Bind(2, goal.playlistId);
            stmt.Bind(3, goal.targetTier);
            stmt.Bind(4, goal.targetMmr);
            stmt.Bind(5, goal.updatedAtUnix);
            stmt.Execute();
            return true;
        } catch (const std::exception& e) {
            Log("saving a rank goal", e);
            return false;
        }
    }

    std::optional<ProProgress::RankGoal> ProProgressRepository::GetRankGoal(sqlite::Connection& db, const std::string& account, int playlistId) {
        if (!db.IsOpen()) return std::nullopt;
        try {
            sqlite::Statement stmt(db, "SELECT target_tier,target_mmr,updated_at FROM ProRankGoals WHERE account=?1 AND playlist_id=?2;");
            stmt.Bind(1, account);
            stmt.Bind(2, playlistId);
            if (stmt.Step())
                return ProProgress::RankGoal{account, playlistId, stmt.Get<int>(0), stmt.Get<std::optional<int>>(1), stmt.Get<int64_t>(2)};
        } catch (const std::exception& e) {
            Log("reading a rank goal", e);
        }
        return std::nullopt;
    }

    bool ProProgressRepository::ClearRankGoal(sqlite::Connection& db, const std::string& account, int playlistId) {
        if (!db.IsOpen()) return false;
        try {
            sqlite::Statement stmt(db, "DELETE FROM ProRankGoals WHERE account=?1 AND playlist_id=?2;");
            stmt.Bind(1, account);
            stmt.Bind(2, playlistId);
            stmt.Execute();
            return true;
        } catch (const std::exception& e) {
            Log("clearing a rank goal", e);
            return false;
        }
    }

} // namespace database::repository
