#include "PendingMatchWrite.hpp"
#include "database/sqlite/Statement.hpp"
#include <iostream>
#include <nlohmann/json.hpp>
#include <stdexcept>

namespace database::repository {
    NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(RatingEvidence, source, receivedAtMs, count, scope, effectiveFromMs, effectiveToMs,
                                       rosterMmr, rosterReceivedAtMs)
    NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(RatingSide, state, mmr, evidence)
    NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(MatchRatingAttribution, ratingKey, segment, ordinal, coverage, counterOriginJson,
                                       pendingOutcomeJson, pre, post)
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(MatchRatingCapture, generation, order)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(MatchRatingWrite, capture, matchGuid, account, attribution, confirmedWin, restored,
                                   endedAtUnixMs, outcome)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(MatchJournalEvent, type, observedAtUnixMs, matchClockSeconds, actorId, actorName,
                                   secondaryId, secondaryName, team, value, ballSpeed, source, eventKey)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(PlayerData, primaryId, name, team, mmr, rankVerificationSource, rankReceivedAtMs,
                                   playlists, playlistMatches, goals, saves, shots, demos, assists, maxGoalSpeed,
                                   fastestGoalTime, score, touches, carTouches)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(MatchStats, boostPickedUpSelf, demoedSelf, crossbarsSelf, maxImpactForceSelf,
                                   maxBallSpeedSelf, ownGoalsSelf)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(SessionBackfillContext, preferredAccount, activeMatchGuids)
namespace SessionRating {
    NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Member, order, account, guid, key, outcomePending)
}
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(GamemodeStat, wins, losses, total)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(SessionTotals, wins, losses, goals, saves, savesTotal, shots, shotsTotal, demos, demosTotal,
                                   demoed, assists, assistsTotal, crossbars, crossbarsTotal, maxGoalSpeed, maxGoalSpeedSelf,
                                   maxBallSpeed, maxBallSpeedSelf, maxImpactForce, maxImpactForceSelf, fastestGoalTime,
                                   fastestGoalTimeSelf, ownGoals, ownGoalsSelf, boostPickedUp, totalMmrChange,
                                   mmrChangeByPlaylist, teamGoals, goalParticipations)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(SessionRecap, valid, endedAtUnix, totals, gamemodes, sessionGeneration, mmrOwnerPrimaryId,
                                   id, account, startedAtUnix, source, matchGuids, ordinaryUnknownFields, ratingGeneration,
                                   ratingMembers, ratingIncludesLegacy)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(MatchSaveSnapshot, arenaName, matchGuid, playlistId, myTeam, myPrimaryId,
                                   endedAtUnixMs, durationSeconds, overtimeSeconds, events, ratingCapture, gamemode,
                                   winnerTeam, validResult, voidReason, score, roster, localMmrNeedsReconciliation,
                                   resultPending, localRating, localStats)

namespace database {
    using Json = nlohmann::json;
    using Capture = PendingMatchWrite::Capture;
    using Decision = PendingMatchWrite::Decision;

    NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Decision, matchId, account, won)
    NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(PendingMatchWrite::Recap, session, backfill, update)

    namespace {
        constexpr int kMaxJournalBytes = 16 * 1024 * 1024;
        constexpr int kMaxEntries = 512;

        Json Encode(const PendingMatchWrite& write) {
            Json entry;
            if (const auto* save = std::get_if<Capture>(&write.data)) {
                entry["capture"] = save->snapshot;
                entry["backfill"] = save->backfill;
                entry["holder"] = save->attribution.holder;
                if (save->snapshot.analytics) entry["analytics"] = MatchAnalyticsToJson(*save->snapshot.analytics);
            } else if (const auto* decision = std::get_if<Decision>(&write.data)) {
                entry["decision"] = *decision;
            } else if (const auto* recap = std::get_if<PendingMatchWrite::Recap>(&write.data)) {
                entry["recap"] = *recap;
            } else {
                entry["ratings"] = std::get<PendingMatchWrite::Ratings>(write.data);
            }
            return entry;
        }

        PendingMatchWrite Decode(const Json& entry) {
            if (entry.contains("capture")) {
                Capture save;
                entry.at("capture").get_to(save.snapshot);
                entry.at("backfill").get_to(save.backfill);
                entry.at("holder").get_to(save.attribution.holder);
                if (entry.contains("analytics")) save.snapshot.analytics = MatchAnalyticsFromJson(entry.at("analytics"));
                if (save.snapshot.localRating && save.snapshot.localRating->pre.state == repository::RatingSideState::Observed &&
                    !save.snapshot.localRating->pre.evidence) throw std::runtime_error("Missing opening rating evidence");
                return {std::move(save), true};
            }
            if (entry.contains("decision")) return {entry.at("decision").get<Decision>(), true};
            if (entry.contains("recap")) return {entry.at("recap").get<PendingMatchWrite::Recap>(), true};
            return {entry.at("ratings").get<PendingMatchWrite::Ratings>(), true};
        }
    }

    void PendingMatchWrite::AppendToJournal(sqlite::Connection& db) {
        try {
            auto item = Encode(*this).dump();
            if (item.size() > kMaxJournalBytes - 2) throw std::length_error("Match write exceeds journal capacity");
            sqlite::Statement append(db, R"(
                INSERT INTO Settings (key, value) VALUES ('unsaved_match_writes_v1', json_array(json(?1)))
                ON CONFLICT(key) DO UPDATE SET value = json_insert(value, '$[#]', json(?1))
                WHERE length(CAST(value AS BLOB)) + length(CAST(?1 AS BLOB)) + 1 <= ?2 AND json_array_length(value) < ?3;
            )");
            append.Bind(1, item);
            append.Bind(2, kMaxJournalBytes);
            append.Bind(3, kMaxEntries);
            append.Execute();
            journaled = db.Changes() == 1;
            if (!journaled) std::cerr << "[Database] Match recovery journal full. Keeping remaining writes in memory.\n";
        } catch (const std::exception& e) {
            std::cerr << "[Database] Match write retained in memory only: " << e.what() << "\n";
        }
    }

    void PendingMatchWrite::Acknowledge(sqlite::Connection& db) {
        // The entry and the row must commit together, even when the game has no GUID
        db.Execute("DELETE FROM Settings WHERE key = 'unsaved_match_writes_v1' AND json_array_length(value) = 1;"
                   "UPDATE Settings SET value = json_remove(value, '$[0]') WHERE key = 'unsaved_match_writes_v1';");
    }

    std::deque<PendingMatchWrite> PendingMatchWrite::Restore(sqlite::Connection& db) {
        std::deque<PendingMatchWrite> writes;
        sqlite::Statement saved(db, R"(
            SELECT CASE WHEN length(CAST(value AS BLOB)) <= ?1 AND json_array_length(value) <= ?2 THEN value END
            FROM Settings WHERE key = 'unsaved_match_writes_v1';
        )");
        saved.Bind(1, kMaxJournalBytes);
        saved.Bind(2, kMaxEntries);
        if (!saved.Step()) return writes;
        if (saved.IsNull(0)) throw std::runtime_error("Invalid match recovery journal");
        const auto entries = Json::parse(saved.Get<std::string>(0));
        if (!entries.is_array()) throw std::runtime_error("Invalid match recovery journal");
        for (const auto& entry : entries)
            writes.push_back(Decode(entry));
        return writes;
    }
}
