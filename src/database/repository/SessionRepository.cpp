#include "SessionRepository.hpp"
#include "core/state/SessionAggregate.hpp"
#include "core/game/GamemodeUtils.hpp"
#include "core/game/Insights.hpp"
#include "database/PendingMatchWrite.hpp"
#include "database/repository/MatchRatingAttributions.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "database/sqlite/Statement.hpp"
#include "database/sqlite/Transaction.hpp"
#include <algorithm>
#include <ctime>
#include <iostream>
#include <nlohmann/json.hpp>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace database::repository {

    namespace {

        using Json = nlohmann::json;

        int64_t ExactSession(sqlite::Connection& db, const std::string& generation) {
            sqlite::Statement query(db, "SELECT id FROM Sessions WHERE rating_generation = ?1;");
            query.Bind(1, generation);
            return query.Step() ? query.Get<int64_t>(0) : 0;
        }

        int LinkNativeMatches(sqlite::Connection& db, int64_t id, const std::string& generation) {
            sqlite::Statement link(db, "UPDATE Matches SET session_id = ?1 WHERE rating_generation = ?2 AND session_id IS NULL;");
            link.Bind(1, id);
            link.Bind(2, generation);
            link.Execute();
            return db.Changes();
        }

        std::vector<SessionRating::Member> NativeMembers(sqlite::Connection& db, int64_t id,
                                                         const std::string& generation) {
            sqlite::Statement query(db, R"(
                SELECT m.rating_order, m.rating_owner, COALESCE(m.match_guid, ''), m.playlist_id,
                       m.result_pending, p.id
                FROM Matches m LEFT JOIN MatchPlayers p ON p.match_id = m.id AND p.primary_id = m.rating_owner
                WHERE m.session_id = ?1 AND m.rating_generation = ?2 ORDER BY m.rating_order, m.id;
            )");
            query.Bind(1, id);
            query.Bind(2, generation);
            std::vector<SessionRating::Member> rows;
            while (query.Step()) {
                auto key = PlaylistMetadata::MmrKey(query.Get<int>(3));
                if (key.empty()) continue;
                rows.push_back({query.Get<int64_t>(0), query.Get<std::string>(1), query.Get<std::string>(2),
                                std::move(key), query.Get<bool>(4),
                                query.IsNull(5) ? std::nullopt : MatchRatingAttributions::Read(db, query.Get<int64_t>(5))});
            }
            return rows;
        }

        struct LegacySessionChange {
            bool hasLegacy = false;
            bool hasNative = false;
            bool includesLegacyRatings = false;
            std::map<std::string, int> changes;
        };

        LegacySessionChange ReadLegacySessionChange(sqlite::Connection& db, int64_t id, const std::string& account) {
            LegacySessionChange result;
            struct Track {
                int first = 0;
                int last = 0;
                int count = 0;
                bool moved = false;
                bool legacy = false;
            };
            std::map<std::string, Track> tracks;
            const std::string sql = std::string(R"(
                SELECT m.gamemode, COALESCE(m.player_count, 0), m.playlist_id,
                       p.mmr, COALESCE(p.mmr_estimated, 0), r.player_row_id, p.id,
            )") + kJoinedRatingColumns +
                                    R"(
                FROM Matches m
                LEFT JOIN MatchPlayers p ON p.match_id = m.id AND p.primary_id = ?2
                LEFT JOIN MatchRatingAttributions r ON r.player_row_id = p.id
                WHERE m.session_id = ?1 ORDER BY m.timestamp, m.id;
            )";
            sqlite::Statement stmt(db, sql);
            stmt.Bind(1, id);
            stmt.Bind(2, account);
            while (stmt.Step()) {
                if (stmt.IsNull(6)) continue;
                const bool legacy = stmt.IsNull(5);
                result.hasLegacy |= legacy;
                result.hasNative |= !legacy;
                const int playlist = stmt.Get<int>(2);
                const bool known = !stmt.IsNull(2) && PlaylistMetadata::IsKnown(playlist);
                auto mode = stmt.Get<std::string>(0);
                auto key = mode;
                if (known) {
                    mode = PlaylistMetadata::StorageMode(playlist);
                    key = PlaylistMetadata::MmrKey(playlist);
                } else if (mode.empty()) {
                    mode = GamemodeUtils::InferFromPlayerCount(stmt.Get<int>(1));
                    key = mode;
                }
                if (key.empty() || (known && PlaylistMetadata::IsCasual(playlist)) ||
                    mode == "casual" || !GamemodeUtils::IsTrackedCompetitiveMode(mode)) continue;
                std::optional<int> mmr;
                if (legacy && !stmt.Get<bool>(4)) {
                    mmr = AdaptLegacyRating({}, stmt.Get<std::optional<int>>(3)).after;
                } else if (!legacy) {
                    const auto row = MatchRatingAttributions::ReadJoined(stmt, 7);
                    if (row && row->post.state == RatingSideState::Observed) mmr = row->post.mmr;
                }
                if (!mmr || *mmr <= 0) continue;
                auto& track = tracks[key];
                if (track.count == 0)
                    track.first = *mmr;
                else if (*mmr != track.first)
                    track.moved = true;
                track.last = *mmr;
                ++track.count;
                track.legacy |= legacy;
            }
            for (const auto& [key, track] : tracks) {
                if (track.count >= 2 && track.moved) {
                    result.changes[key] = track.last - track.first;
                    result.includesLegacyRatings |= track.legacy;
                }
            }
            return result;
        }

        void SetLegacySessionChange(SessionRecap& recap, LegacySessionChange change) {
            recap.totals.rating.reset();
            recap.totals.mmrChangeByPlaylist = std::move(change.changes);
            recap.totals.totalMmrChange = static_cast<float>(
                CalculateTrackedSessionMmrChange(recap.totals.mmrChangeByPlaylist));
            recap.ratingIncludesLegacy = change.includesLegacyRatings;
        }

        Json RatingMembership(const std::vector<SessionRating::Member>& members) {
            auto json = Json::array();
            for (const auto& member : members)
                json.push_back(Json::array({member.order, member.account, member.key, member.guid, member.outcomePending}));
            return json;
        }

        void ReadRatingMembership(sqlite::Connection& db, const Json& totals, SessionRecap& recap) {
            const auto unknown = [&] {
                SessionRating::Totals facts;
                facts.ranked.status = SessionRating::Status::Unknown;
                recap.totals.SetRating(std::move(facts));
            };
            if (!totals.is_object() || !totals.contains("ratingLedgerVersion") || totals["ratingLedgerVersion"] != 1 ||
                !totals.contains("ratingMembers") || !totals["ratingMembers"].is_array()) {
                unknown();
                return;
            }
            const auto saved = NativeMembers(db, recap.id, recap.ratingGeneration);
            int64_t last = 0;
            for (const auto& encoded : totals["ratingMembers"]) {
                if (!encoded.is_array() || encoded.size() != 5 || !encoded[0].is_number_integer() ||
                    !encoded[1].is_string() || !encoded[2].is_string() || !encoded[3].is_string() || !encoded[4].is_boolean()) {
                    unknown();
                    return;
                }
                const auto order = encoded[0].get<int64_t>();
                if (order <= last) {
                    unknown();
                    return;
                }
                last = order;
                SessionRating::Member expected{order, encoded[1].get<std::string>(), encoded[3].get<std::string>(), encoded[2].get<std::string>(), encoded[4].get<bool>(), {}};
                const auto it = std::ranges::lower_bound(saved, order, {}, &SessionRating::Member::order);
                if (it != saved.end() && it->order == order && it->account == expected.account &&
                    it->key == expected.key && it->guid == expected.guid && it->outcomePending == expected.outcomePending)
                    expected.attribution = it->attribution;
                recap.ratingMembers.push_back(std::move(expected));
            }
            recap.totals.SetRating(SessionRating::Fold(recap.ratingMembers, recap.account, true));
        }

        std::string SerializeMmrChangeJson(const std::map<std::string, int>& changes) {
            nlohmann::json obj = nlohmann::json::object();
            for (const auto& [playlist, delta] : changes) {
                if (!playlist.empty()) obj[playlist] = delta;
            }
            return obj.dump();
        }

        nlohmann::json BuildTotalsJson(const SessionRecap& recap) {
            const auto& t = recap.totals;
            nlohmann::json gamemodesObj = nlohmann::json::object();
            for (const auto& [mode, gm] : recap.gamemodes) {
                if (!mode.empty()) {
                    gamemodesObj[mode] = {{"wins", gm.wins}, {"losses", gm.losses}, {"total", gm.total}};
                }
            }
            nlohmann::json obj = {
                {"totalMmrChange", t.totalMmrChange},
                {"sessionGeneration", recap.sessionGeneration},
                {"gamemodes", std::move(gamemodesObj)},
            };
            if (!recap.ratingGeneration.empty()) {
                obj.erase("totalMmrChange");
                obj["ratingLedgerVersion"] = 1;
                obj["ratingMembers"] = RatingMembership(recap.ratingMembers);
            }
            ForEachOrdinaryField([&](const char* name, auto, auto member, OrdinaryFoldKind) {
                obj[name] = t.*member;
            });
            if (recap.source == "backfill") {
                obj["ordinaryAggregateVersion"] = 1;
                obj["ordinaryUnknownFields"] = recap.ordinaryUnknownFields;
            }
            return obj;
        }

        void ParseSessionRecapJson(const std::string& mmrJsonStr,
                                   const std::string& totalsJsonStr,
                                   SessionRecap& recap) {
            const nlohmann::json obj = nlohmann::json::parse(totalsJsonStr, nullptr, false);
            if (!totalsJsonStr.empty()) {
                if (obj.is_object()) {
                    auto& t = recap.totals;
                    if (recap.source == "backfill") {
                        const auto version = obj.find("ordinaryAggregateVersion");
                        const auto unknown = obj.find("ordinaryUnknownFields");
                        const bool valid = version != obj.end() && version->is_number_integer() && *version == 1 &&
                                           unknown != obj.end() && unknown->is_array() &&
                                           std::all_of(unknown->begin(), unknown->end(), [](const auto& v) { return v.is_string(); });
                        if (valid) {
                            for (const auto& name : *unknown)
                                recap.ordinaryUnknownFields.insert(name.get<std::string>());
                        }
                        ForEachOrdinaryField([&](const char* name, auto, auto member, OrdinaryFoldKind) {
                            const auto value = obj.find(name);
                            if (!valid || value == obj.end() || !value->is_number()) {
                                if (std::string_view(name) != "wins" && std::string_view(name) != "losses")
                                    recap.ordinaryUnknownFields.insert(name);
                            } else if (recap.HasKnownOrdinary(name)) {
                                using Value = std::remove_cvref_t<decltype(t.*member)>;
                                t.*member = value->get<Value>();
                            }
                        });
                    } else {
                        ForEachOrdinaryField([&](const char* name, auto, auto member, OrdinaryFoldKind) {
                            t.*member = obj.value(name, t.*member);
                        });
                    }
                    recap.sessionGeneration = obj.value("sessionGeneration", uint64_t{0});
                    if (obj.contains("gamemodes") && obj["gamemodes"].is_object()) {
                        for (auto it = obj["gamemodes"].begin(); it != obj["gamemodes"].end(); ++it) {
                            if (it.value().is_object()) {
                                GamemodeStat gm;
                                gm.wins = it.value().value("wins", 0);
                                gm.losses = it.value().value("losses", 0);
                                gm.total = it.value().value("total", gm.wins + gm.losses);
                                recap.gamemodes[it.key()] = gm;
                            }
                        }
                    }
                }
            }
            if (recap.source == "backfill" && !obj.is_object()) {
                ForEachOrdinaryField([&](const char* name, auto, auto, OrdinaryFoldKind) {
                    if (std::string_view(name) != "wins" && std::string_view(name) != "losses")
                        recap.ordinaryUnknownFields.insert(name);
                });
            }
            if (!mmrJsonStr.empty()) {
                const nlohmann::json mmrObj = nlohmann::json::parse(mmrJsonStr, nullptr, false);
                if (mmrObj.is_object()) {
                    for (auto it = mmrObj.begin(); it != mmrObj.end(); ++it) {
                        if (it.value().is_number_integer()) {
                            recap.totals.mmrChangeByPlaylist[it.key()] = it.value().get<int>();
                        }
                    }
                }
            }
            recap.totals.totalMmrChange = static_cast<float>(
                CalculateTrackedSessionMmrChange(recap.totals.mmrChangeByPlaylist));
        }

    } // namespace

    void SessionRepository::RefreshMixedRating(sqlite::Connection& db, int64_t id) {
        if (id <= 0) return;
        sqlite::Statement saved(db, "SELECT account, totals_json, rating_generation FROM Sessions WHERE id = ?1;");
        saved.Bind(1, id);
        if (!saved.Step()) return;
        const auto account = saved.Get<std::string>(0);
        auto totals = Json::parse(saved.Get<std::string>(1), nullptr, false);
        const bool nativeSession = !saved.IsNull(2);
        saved.Reset();
        if (!totals.is_object()) totals = Json::object();
        auto legacy = ReadLegacySessionChange(db, id, account);
        if (!(legacy.hasNative && (legacy.hasLegacy || !nativeSession)) &&
            !(nativeSession && legacy.hasLegacy) && !totals.contains("ratingIncludesLegacy")) return;
        if (nativeSession && !legacy.hasLegacy) {
            totals.erase("ratingIncludesLegacy");
            sqlite::Statement update(db, "UPDATE Sessions SET totals_json = ?1, mmr_change_json = '{}' WHERE id = ?2;");
            update.Bind(1, totals.dump());
            update.Bind(2, id);
            update.Execute();
            return;
        }
        totals["ratingIncludesLegacy"] = legacy.includesLegacyRatings;
        sqlite::Statement update(db, "UPDATE Sessions SET totals_json = ?1, mmr_change_json = ?2 WHERE id = ?3;");
        update.Bind(1, totals.dump());
        update.Bind(2, SerializeMmrChangeJson(legacy.changes));
        update.Bind(3, id);
        update.Execute();
    }

    bool SessionRepository::HasUnversionedBackfills(sqlite::Connection& db) {
        if (!db.IsOpen()) return false;
        try {
            sqlite::Statement stmt(db, R"(
                SELECT 1 FROM Sessions WHERE source = 'backfill' AND
                    CASE WHEN json_valid(totals_json)
                        THEN json_type(totals_json, '$.ordinaryAggregateVersion') IS NULL
                        ELSE 1 END LIMIT 1;
            )");
            return stmt.Step();
        } catch (const std::exception& e) {
            std::cerr << "[Database] Check backfill version failed: " << e.what() << "\n";
            return false;
        }
    }

    bool SessionRepository::HasUnlinkedMatches(sqlite::Connection& db) {
        if (!db.IsOpen()) return false;

        const char* sql = "SELECT 1 FROM Matches WHERE session_id IS NULL AND COALESCE(result_pending, 0) = 0 LIMIT 1;";
        try {
            sqlite::Statement stmt(db, sql);
            return stmt.Step();
        } catch (...) {
            return false;
        }
    }

    void SessionRepository::LinkSessionMatches(sqlite::Connection& db, int64_t sessionId,
                                               const std::string& account,
                                               int64_t startedAt,
                                               int64_t endedAt,
                                               const std::vector<std::string>& matchGuids,
                                               int expectedGames,
                                               int64_t& outEarliestMatchTs,
                                               int64_t& outLatestMatchTs) {
        outEarliestMatchTs = 0;
        outLatestMatchTs = 0;
        if (!db.IsOpen() || sessionId <= 0) return;

        if (!matchGuids.empty()) {
            const char* guidSql =
                "UPDATE Matches SET session_id = ?1 WHERE match_guid = ?2 AND (session_id IS NULL OR session_id = ?1);";
            try {
                sqlite::Statement guidStmt(db, guidSql);
                for (const auto& guid : matchGuids) {
                    if (guid.empty()) continue;
                    guidStmt.Reset();
                    guidStmt.Bind(1, sessionId);
                    guidStmt.Bind(2, guid);
                    (void)guidStmt.Step();
                }
            } catch (...) {
            }
        }

        if (!account.empty() && endedAt > 0) {
            const int64_t rangeStart = startedAt > 0 ? (std::min)(startedAt, endedAt)
                                                     : (endedAt - Insights::kSessionGapSeconds);
            const int64_t rangeEnd = (std::max)(startedAt, endedAt);
            const char* rangeSql = R"(
            UPDATE Matches
            SET session_id = ?1
            WHERE session_id IS NULL
              AND CAST(strftime('%s', timestamp) AS INTEGER) BETWEEN ?2 AND ?3
              AND EXISTS (
                  SELECT 1 FROM MatchPlayers p
                  WHERE p.match_id = Matches.id AND p.primary_id = ?4 AND COALESCE(p.is_opponent, 0) = 0
              );
        )";
            try {
                sqlite::Statement rangeStmt(db, rangeSql);
                rangeStmt.Bind(1, sessionId);
                rangeStmt.Bind(2, rangeStart);
                rangeStmt.Bind(3, rangeEnd);
                rangeStmt.Bind(4, account);
                (void)rangeStmt.Step();
            } catch (...) {
            }
        }

        int linkedCount = 0;
        try {
            sqlite::Statement cntStmt(db, "SELECT COUNT(*) FROM Matches WHERE session_id = ?1;");
            cntStmt.Bind(1, sessionId);
            if (cntStmt.Step()) {
                linkedCount = cntStmt.Get<int>(0);
            }
        } catch (...) {
        }

        if (linkedCount == 0 && expectedGames > 0 && !account.empty()) {
            std::vector<std::pair<int64_t, int64_t>> candidates;
            const char* candSql = R"(
            SELECT Matches.id, CAST(strftime('%s', Matches.timestamp) AS INTEGER)
            FROM Matches
            WHERE Matches.session_id IS NULL
              AND EXISTS (
                  SELECT 1 FROM MatchPlayers p
                  WHERE p.match_id = Matches.id AND p.primary_id = ?1 AND COALESCE(p.is_opponent, 0) = 0
              )
            ORDER BY Matches.timestamp DESC, Matches.id DESC
            LIMIT ?2;
        )";
            try {
                sqlite::Statement candStmt(db, candSql);
                candStmt.Bind(1, account);
                candStmt.Bind(2, expectedGames);
                while (candStmt.Step()) {
                    candidates.emplace_back(candStmt.Get<int64_t>(0), candStmt.Get<int64_t>(1));
                }
            } catch (...) {
            }

            if (!candidates.empty()) {
                try {
                    sqlite::Statement linkStmt(db, "UPDATE Matches SET session_id = ?1 WHERE id = ?2;");
                    int64_t prevTs = candidates.front().second;
                    for (const auto& [mid, ts] : candidates) {
                        if (prevTs - ts > Insights::kSessionGapSeconds) break;
                        prevTs = ts;
                        linkStmt.Reset();
                        linkStmt.Bind(1, sessionId);
                        linkStmt.Bind(2, mid);
                        (void)linkStmt.Step();
                    }
                } catch (...) {
                }
            }
        }

        try {
            const char* minMaxSql =
                "SELECT MIN(CAST(strftime('%s', timestamp) AS INTEGER)), MAX(CAST(strftime('%s', timestamp) AS INTEGER)) "
                "FROM Matches WHERE session_id = ?1;";
            sqlite::Statement minMaxStmt(db, minMaxSql);
            minMaxStmt.Bind(1, sessionId);
            if (minMaxStmt.Step() && !minMaxStmt.IsNull(0)) {
                outEarliestMatchTs = minMaxStmt.Get<int64_t>(0);
                outLatestMatchTs = minMaxStmt.Get<int64_t>(1);
            }
        } catch (...) {
        }
        RefreshMixedRating(db, sessionId);
    }

    int64_t SessionRepository::SaveSession(sqlite::Connection& db, const SessionRecap& recap,
                                           std::map<std::pair<std::string, uint64_t>, std::pair<int64_t, int64_t>>* sessionIdByGeneration,
                                           bool journaled) {
        if (!db.IsOpen()) return 0;
        if (recap.totals.wins + recap.totals.losses <= 0 && !recap.valid) return 0;

        const auto& account = recap.account.empty() ? recap.mmrOwnerPrimaryId : recap.account;
        if (!recap.ratingGeneration.empty()) {
            if (const auto exact = ExactSession(db, recap.ratingGeneration); exact > 0) {
                SessionRecap updated = recap;
                updated.id = exact;
                return UpdateSession(db, updated, sessionIdByGeneration, journaled) ? exact : 0;
            }
        }

        const std::string source = !recap.source.empty() ? recap.source : "live";
        const auto genKey = std::make_pair(account, recap.sessionGeneration);
        if (recap.ratingGeneration.empty() && source == "live" && recap.id == 0 && sessionIdByGeneration) {
            auto it = sessionIdByGeneration->find(genKey);
            if (it != sessionIdByGeneration->end() &&
                it->second.first > 0 &&
                it->second.second == recap.endedAtUnix) {
                SessionRecap withId = recap;
                withId.id = it->second.first;
                withId.account = account;
                if (!UpdateSession(db, withId, sessionIdByGeneration, journaled)) return 0;
                return it->second.first;
            }
        }

        const int64_t endedAt = recap.endedAtUnix > 0 ? recap.endedAtUnix : static_cast<int64_t>(std::time(nullptr));
        int64_t startedAt = recap.startedAtUnix > 0 ? (std::min)(recap.startedAtUnix, endedAt) : endedAt;
        const std::string mmrJson = recap.ratingGeneration.empty() ? SerializeMmrChangeJson(recap.totals.mmrChangeByPlaylist) : "{}";
        const std::string totalsJson = BuildTotalsJson(recap).dump();

        try {
            sqlite::Transaction tx(db, sqlite::TransactionType::Immediate);

            const char* insertSql = R"(
            INSERT INTO Sessions (account, started_at, ended_at, wins, losses, mmr_change_json, totals_json, source, rating_generation)
            VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9);
        )";
            sqlite::Statement stmt(db, insertSql);
            stmt.Bind(1, account);
            stmt.Bind(2, startedAt);
            stmt.Bind(3, endedAt);
            stmt.Bind(4, recap.totals.wins);
            stmt.Bind(5, recap.totals.losses);
            stmt.Bind(6, mmrJson);
            stmt.Bind(7, totalsJson);
            stmt.Bind(8, source);
            if (!recap.ratingGeneration.empty()) stmt.Bind(9, recap.ratingGeneration);
            stmt.Execute();

            const int64_t sessionId = db.LastInsertRowId();
            int64_t earliestTs = 0;
            int64_t latestTs = 0;
            if (recap.ratingGeneration.empty()) {
                LinkSessionMatches(db, sessionId, account, recap.startedAtUnix, endedAt, recap.matchGuids,
                                   recap.totals.wins + recap.totals.losses, earliestTs, latestTs);
            } else {
                LinkNativeMatches(db, sessionId, recap.ratingGeneration);
                RefreshMixedRating(db, sessionId);
            }

            if (recap.startedAtUnix <= 0 && earliestTs > 0) {
                startedAt = (std::min)(earliestTs, endedAt);
                sqlite::Statement updStart(db, "UPDATE Sessions SET started_at = ?1 WHERE id = ?2;");
                updStart.Bind(1, startedAt);
                updStart.Bind(2, sessionId);
                updStart.Execute();
            }

            if (journaled) PendingMatchWrite::Acknowledge(db);
            tx.Commit();

            if (recap.ratingGeneration.empty() && source == "live" && sessionIdByGeneration) {
                (*sessionIdByGeneration)[genKey] = {sessionId, endedAt};
            }
            return sessionId;
        } catch (const std::exception& e) {
            std::cerr << "[Database] SaveSession failed: " << e.what() << "\n";
            return 0;
        }
    }

    bool SessionRepository::UpdateSession(sqlite::Connection& db, const SessionRecap& recap,
                                          std::map<std::pair<std::string, uint64_t>, std::pair<int64_t, int64_t>>* sessionIdByGeneration,
                                          bool journaled) {
        if (!db.IsOpen()) return false;

        const auto& account = recap.account.empty() ? recap.mmrOwnerPrimaryId : recap.account;
        int64_t sessionId = recap.id;
        if (!recap.ratingGeneration.empty()) {
            sessionId = ExactSession(db, recap.ratingGeneration);
        } else if (sessionId <= 0 && sessionIdByGeneration) {
            const auto it = sessionIdByGeneration->find(std::make_pair(account, recap.sessionGeneration));
            if (it != sessionIdByGeneration->end()) {
                sessionId = it->second.first;
            }
        }
        if (sessionId <= 0) {
            return SaveSession(db, recap, sessionIdByGeneration, journaled) > 0;
        }

        const std::string mmrJson = recap.ratingGeneration.empty() ? SerializeMmrChangeJson(recap.totals.mmrChangeByPlaylist) : "{}";
        const std::string totalsJson = BuildTotalsJson(recap).dump();

        try {
            sqlite::Transaction tx(db, sqlite::TransactionType::Immediate);

            const char* updateSql = R"(
            UPDATE Sessions
            SET wins = ?1,
                losses = ?2,
                mmr_change_json = ?3,
                totals_json = ?4,
                ended_at = CASE WHEN ?5 > COALESCE(ended_at, 0) THEN ?5 ELSE ended_at END
            WHERE id = ?6;
        )";
            sqlite::Statement stmt(db, updateSql);
            stmt.Bind(1, recap.totals.wins);
            stmt.Bind(2, recap.totals.losses);
            stmt.Bind(3, mmrJson);
            stmt.Bind(4, totalsJson);
            stmt.Bind(5, recap.endedAtUnix);
            stmt.Bind(6, sessionId);
            stmt.Execute();

            int64_t earliestTs = 0;
            int64_t latestTs = 0;
            if (recap.ratingGeneration.empty()) {
                LinkSessionMatches(db, sessionId, account, recap.startedAtUnix, recap.endedAtUnix, recap.matchGuids,
                                   recap.totals.wins + recap.totals.losses, earliestTs, latestTs);
            } else {
                LinkNativeMatches(db, sessionId, recap.ratingGeneration);
                RefreshMixedRating(db, sessionId);
            }

            if (journaled) PendingMatchWrite::Acknowledge(db);
            tx.Commit();
            return true;
        } catch (const std::exception& e) {
            std::cerr << "[Database] UpdateSession failed: " << e.what() << "\n";
            return false;
        }
    }

    static int FoldStoredMatches(sqlite::Connection& db, SessionRecap& recap, int64_t matchId);

    static bool AddConfirmedMatch(sqlite::Connection& db, int64_t id, const std::string& account, int64_t matchId, Json& totals) {
        SessionRecap recap;
        recap.id = id;
        recap.account = account;
        ForEachOrdinaryField([&](const char* name, auto, auto member, OrdinaryFoldKind) {
            recap.totals.*member = totals.value(name, recap.totals.*member);
        });
        if (FoldStoredMatches(db, recap, matchId) != 1) return false;
        // A saved game lacks some live counters. Keep their previous values rather than zeroing them.
        ForEachOrdinaryField([&](const char* name, auto, auto member, OrdinaryFoldKind) {
            if (!recap.ordinaryUnknownFields.contains(name)) totals[name] = recap.totals.*member;
        });
        for (const auto& [mode, result] : recap.gamemodes) {
            auto& data = totals["gamemodes"][mode];
            if (!data.is_object()) data = Json::object();
            data["wins"] = data.value("wins", 0) + result.wins;
            data["losses"] = data.value("losses", 0) + result.losses;
            data["total"] = data.value("total", 0) + result.total;
        }
        return true;
    }

    bool SessionRepository::CountLegacyResult(sqlite::Connection& db, int64_t id, const std::string& account, int64_t matchId, bool won) {
        sqlite::Statement saved(db, "SELECT COALESCE(NULLIF(account, ''), ?2), totals_json, source, wins, losses FROM Sessions WHERE id = ?1;");
        saved.Bind(1, id);
        saved.Bind(2, account);
        if (!saved.Step()) return true;
        const auto owner = saved.Get<std::string>(0);
        auto totals = Json::parse(saved.Get<std::string>(1), nullptr, false);
        const bool backfill = saved.Get<std::string>(2) == "backfill";
        if (!totals.is_object()) totals = Json::object();
        totals["wins"] = saved.Get<int>(3);
        totals["losses"] = saved.Get<int>(4);
        saved.Reset();
        if (backfill) return RecomputeBackfillSession(db, id, owner);
        if (!AddConfirmedMatch(db, id, owner, matchId, totals)) return false;
        sqlite::Statement update(db, "UPDATE Sessions SET totals_json = ?1, wins = COALESCE(wins, 0) + ?3, losses = COALESCE(losses, 0) + ?4 WHERE id = ?2;");
        update.Bind(1, totals.dump());
        update.Bind(2, id);
        update.Bind(3, won ? 1 : 0);
        update.Bind(4, won ? 0 : 1);
        update.Execute();
        RefreshMixedRating(db, id);
        return true;
    }

    bool SessionRepository::ResolveRatingMember(sqlite::Connection& db, const std::string& generation,
                                                const std::string& guid, int64_t matchId, std::optional<bool> won, bool reconstruct) {
        if (generation.empty()) return true;
        auto id = ExactSession(db, generation);
        if (!id) {
            if (!won || !reconstruct) return true;
            sqlite::Statement insert(db, R"(
                INSERT INTO Sessions (account, started_at, ended_at, wins, losses, mmr_change_json, totals_json, source, rating_generation)
                SELECT rating_owner, unixepoch(timestamp), unixepoch(timestamp), 0, 0, '{}', '{}', 'backfill', rating_generation
                FROM Matches WHERE rating_generation = ?1 AND match_guid = ?2;
            )");
            insert.Bind(1, generation);
            insert.Bind(2, guid);
            insert.Execute();
            id = db.LastInsertRowId();
        }
        LinkNativeMatches(db, id, generation);
        sqlite::Statement saved(db, "SELECT account, totals_json, source, wins, losses FROM Sessions WHERE id = ?1;");
        saved.Bind(1, id);
        if (!saved.Step()) return false;
        const auto account = saved.Get<std::string>(0);
        auto totals = Json::parse(saved.Get<std::string>(1), nullptr, false);
        const bool backfill = saved.Get<std::string>(2) == "backfill";
        if (!totals.is_object()) return false;
        totals["wins"] = saved.Get<int>(3);
        totals["losses"] = saved.Get<int>(4);
        saved.Reset();

        if (totals.value("ratingLedgerVersion", 0) == 1 && totals.contains("ratingMembers") &&
            totals["ratingMembers"].is_array()) {
            auto& members = totals["ratingMembers"];
            const auto it = std::find_if(members.begin(), members.end(), [&](const auto& entry) {
                return entry.is_array() && entry.size() == 5 && entry[3] == guid;
            });
            if (it != members.end()) {
                // A live recap can already include a result whose match write was delayed
                if (won && !backfill && (*it)[4] == false) {
                    RefreshMixedRating(db, id);
                    return true;
                }
                if (won)
                    (*it)[4] = false;
                else
                    members.erase(it);
            }
        } else if (backfill) {
            totals["ratingLedgerVersion"] = 1;
            totals["ratingMembers"] = RatingMembership(NativeMembers(db, id, generation));
        }
        if (won && !backfill && !AddConfirmedMatch(db, id, account, matchId, totals)) return false;
        sqlite::Statement update(db, "UPDATE Sessions SET totals_json = ?1, wins = COALESCE(wins, 0) + ?3, losses = COALESCE(losses, 0) + ?4 WHERE id = ?2;");
        update.Bind(1, totals.dump());
        update.Bind(2, id);
        update.Bind(3, won && *won && !backfill ? 1 : 0);
        update.Bind(4, won && !*won && !backfill ? 1 : 0);
        update.Execute();
        RefreshMixedRating(db, id);
        if (won && backfill) return RecomputeBackfillSession(db, id, account, true);
        return true;
    }

    static int FoldStoredMatches(sqlite::Connection& db, SessionRecap& recap, int64_t matchId) {
        const char* sql = R"(
            SELECT CAST(strftime('%s', m.timestamp) AS INTEGER),
                   m.win <> COALESCE(mp.is_opponent, 0),
                   CASE WHEN mp.is_opponent THEN m.their_score ELSE m.our_score END, m.gamemode,
                   COALESCE(m.player_count, 0), m.playlist_id,
                   mp.mmr, COALESCE(mp.mmr_estimated, 0), COALESCE(m.result_pending, 0), mp.id,
                   mps.match_id, mps.goals, mps.assists, mps.saves, mps.shots, mps.demos,
                   mps.max_goal_speed, mps.fastest_goal_time,
                   mls.match_id, mls.boost_collected, mls.demoed, mls.crossbars,
                   mls.hardest_crossbar, mls.max_ball_speed, mls.own_goals,
                   CASE WHEN (CASE WHEN mp.is_opponent THEN m.their_score ELSE m.our_score END) <= 0 THEN
                       (SELECT CASE WHEN COUNT(*) > 0 AND COUNT(*) = COUNT(ps.goals)
                                    THEN MAX(0, SUM(ps.goals)) ELSE NULL END
                        FROM MatchPlayers teammate
                        LEFT JOIN MatchPlayerStats ps ON ps.match_id = teammate.match_id AND ps.primary_id = teammate.primary_id
                        WHERE teammate.match_id = m.id AND teammate.team = mp.team AND mp.team IN (0, 1))
                   END
            FROM Matches m
            LEFT JOIN MatchPlayers mp ON mp.id = (SELECT MIN(id) FROM MatchPlayers WHERE match_id = m.id AND primary_id = ?2)
            LEFT JOIN MatchPlayerStats mps ON mps.match_id = m.id AND mps.primary_id = ?2
            LEFT JOIN MatchLocalStats mls ON mls.match_id = m.id AND COALESCE(mp.is_opponent, 0) = 0
              AND COALESCE(m.rating_owner, (SELECT primary_id FROM MatchPlayers WHERE match_id = m.id ORDER BY id LIMIT 1), ?2) = ?2
            WHERE m.session_id = ?1 AND (?3 = 0 OR m.id = ?3) ORDER BY m.timestamp ASC, m.id ASC;
        )";
        int rowCount = 0;

        try {
            sqlite::Statement stmt(db, sql);
            stmt.Bind(1, recap.id);
            stmt.Bind(2, recap.account);
            stmt.Bind(3, matchId);

            while (stmt.Step()) {
                const int64_t ts = stmt.Get<int64_t>(0);

                const std::string rawGamemode = stmt.Get<std::string>(3);
                const int playerCount = stmt.Get<int>(4);
                const bool hasPlaylistId = !stmt.IsNull(5);
                const int playlistId = hasPlaylistId ? stmt.Get<int>(5) : -1;
                const bool pending = stmt.Get<bool>(8);
                if (rowCount == 0) {
                    recap.startedAtUnix = ts;
                    recap.endedAtUnix = ts;
                } else {
                    recap.startedAtUnix = (std::min)(recap.startedAtUnix, ts);
                    recap.endedAtUnix = (std::max)(recap.endedAtUnix, ts);
                }
                ++rowCount;

                std::string modeKey = rawGamemode;
                if (hasPlaylistId && PlaylistMetadata::IsKnown(playlistId)) {
                    modeKey = PlaylistMetadata::StorageMode(playlistId);
                } else if (modeKey.empty()) {
                    modeKey = GamemodeUtils::InferFromPlayerCount(playerCount);
                }

                const bool isCasual = (hasPlaylistId && PlaylistMetadata::IsCasual(playlistId)) || modeKey == "casual";
                const std::string breakdownMode = isCasual ? "casual" : modeKey;
                if (!pending) {
                    OrdinaryMatchInput input;
                    const bool win = stmt.Get<int>(1) != 0;
                    input.wins = win ? 1 : 0;
                    input.losses = win ? 0 : 1;
                    if (GamemodeUtils::IsSessionBreakdownMode(breakdownMode)) {
                        auto& gm = recap.gamemodes[breakdownMode];
                        gm.wins += *input.wins;
                        gm.losses += *input.losses;
                        gm.total++;
                    }
                    if (!stmt.IsNull(9) && !stmt.IsNull(10)) {
                        input.goals = stmt.Get<std::optional<int>>(11);
                        input.assists = stmt.Get<std::optional<int>>(12);
                        input.saves = stmt.Get<std::optional<int>>(13);
                        input.shots = stmt.Get<std::optional<int>>(14);
                        input.demos = stmt.Get<std::optional<int>>(15);
                        input.maxGoalSpeedSelf = stmt.Get<float>(16);
                        input.fastestGoalTimeSelf = stmt.Get<float>(17);
                    }
                    if (!stmt.IsNull(18)) {
                        input.boostPickedUp = stmt.Get<std::optional<int>>(19);
                        input.demoed = stmt.Get<std::optional<int>>(20);
                        input.crossbars = stmt.Get<std::optional<int>>(21);
                        input.maxImpactForceSelf = stmt.Get<float>(22);
                        input.maxBallSpeedSelf = stmt.Get<float>(23);
                        input.ownGoalsSelf = stmt.Get<std::optional<int>>(24);
                    }
                    auto teamScore = stmt.Get<std::optional<int>>(2);
                    if (teamScore && *teamScore <= 0) teamScore = stmt.Get<std::optional<int>>(25);
                    input.SetParticipation(modeKey, teamScore);
                    SessionAggregate::Add(input, recap.totals, recap.ordinaryUnknownFields);
                }
            }
        } catch (const std::exception& e) {
            std::cerr << "[Database] Session match query failed: " << e.what() << "\n";
            return -1;
        }
        return rowCount;
    }

    bool SessionRepository::RecomputeBackfillSession(sqlite::Connection& db, int64_t sessionId, const std::string& account, bool ordinaryOnly) {
        if (!db.IsOpen() || sessionId <= 0) return false;
        SessionRecap recap;
        recap.id = sessionId;
        recap.account = account;
        recap.mmrOwnerPrimaryId = account;
        recap.source = "backfill";
        recap.valid = true;

        const int rowCount = FoldStoredMatches(db, recap, 0);
        if (rowCount < 0 || (rowCount == 0 && !ordinaryOnly)) return false;
        for (const char* field : {"savesTotal", "shotsTotal", "demosTotal", "assistsTotal", "crossbarsTotal", "ownGoals",
                                  "maxGoalSpeed", "maxBallSpeed", "maxImpactForce", "fastestGoalTime"})
            recap.ordinaryUnknownFields.insert(field);

        if (ordinaryOnly) {
            try {
                sqlite::Statement old(db, "SELECT totals_json FROM Sessions WHERE id = ?1 AND source = 'backfill';");
                old.Bind(1, sessionId);
                if (!old.Step()) return false;
                auto totals = nlohmann::json::parse(old.Get<std::string>(0), nullptr, false);
                if (!totals.is_object()) totals = nlohmann::json::object();
                const auto updated = BuildTotalsJson(recap);
                ForEachOrdinaryField([&](const char* name, auto, auto, OrdinaryFoldKind) {
                    totals[name] = updated[name];
                });
                totals["gamemodes"] = updated["gamemodes"];
                totals["ordinaryAggregateVersion"] = updated["ordinaryAggregateVersion"];
                totals["ordinaryUnknownFields"] = updated["ordinaryUnknownFields"];
                sqlite::Statement update(db, "UPDATE Sessions SET wins = ?1, losses = ?2, totals_json = ?3 WHERE id = ?4 AND source = 'backfill';");
                update.Bind(1, recap.totals.wins);
                update.Bind(2, recap.totals.losses);
                update.Bind(3, totals.dump());
                update.Bind(4, sessionId);
                update.Execute();
                return true;
            } catch (const std::exception& e) {
                std::cerr << "[Database] Upgrade backfill totals failed: " << e.what() << "\n";
                return false;
            }
        }

        sqlite::Statement generation(db, "SELECT rating_generation FROM Sessions WHERE id = ?1;");
        generation.Bind(1, sessionId);
        if (generation.Step()) recap.ratingGeneration = generation.Get<std::string>(0);
        auto legacy = ReadLegacySessionChange(db, sessionId, account);
        const bool useLegacy = recap.ratingGeneration.empty() || legacy.hasLegacy;
        if (!recap.ratingGeneration.empty()) {
            recap.ratingMembers = NativeMembers(db, sessionId, recap.ratingGeneration);
        }
        const bool mixed = useLegacy && (legacy.hasNative || !recap.ratingGeneration.empty());
        if (useLegacy) {
            SetLegacySessionChange(recap, std::move(legacy));
        } else {
            recap.totals.SetRating(SessionRating::Fold(recap.ratingMembers, account, true));
        }
        auto totals = BuildTotalsJson(recap);
        if (mixed)
            totals["ratingIncludesLegacy"] = recap.ratingIncludesLegacy;
        const std::string totalsJson = totals.dump();

        try {
            const char* updSql = R"(
            UPDATE Sessions
            SET started_at = ?1,
                ended_at = ?2,
                wins = ?3,
                losses = ?4,
                mmr_change_json = COALESCE(?7, mmr_change_json),
                totals_json = ?5
            WHERE id = ?6;
        )";
            sqlite::Statement updStmt(db, updSql);
            updStmt.Bind(1, recap.startedAtUnix);
            updStmt.Bind(2, recap.endedAtUnix);
            updStmt.Bind(3, recap.totals.wins);
            updStmt.Bind(4, recap.totals.losses);
            updStmt.Bind(5, totalsJson);
            updStmt.Bind(6, sessionId);
            updStmt.Bind(7, useLegacy ? SerializeMmrChangeJson(recap.totals.mmrChangeByPlaylist) : "{}");
            updStmt.Execute();
            return true;
        } catch (const std::exception& e) {
            std::cerr << "[Database] RecomputeBackfillSession update failed: " << e.what() << "\n";
            return false;
        }
    }

    int SessionRepository::UpgradeUnversionedBackfills(sqlite::Connection& db) {
        if (!db.IsOpen()) return 0;
        try {
            sqlite::Transaction tx(db, sqlite::TransactionType::Immediate);
            std::vector<std::pair<int64_t, std::string>> sessions;
            sqlite::Statement stmt(db, R"(
                SELECT id, account FROM Sessions WHERE source = 'backfill' AND
                    CASE WHEN json_valid(totals_json)
                        THEN json_type(totals_json, '$.ordinaryAggregateVersion') IS NULL
                        ELSE 1 END;
            )");
            while (stmt.Step())
                sessions.emplace_back(stmt.Get<int64_t>(0), stmt.Get<std::string>(1));
            for (const auto& [id, account] : sessions) {
                if (!RecomputeBackfillSession(db, id, account, true)) {
                    std::cerr << "[Database] Upgrade backfill totals failed for session " << id << "\n";
                    return 0;
                }
            }
            tx.Commit();
            return static_cast<int>(sessions.size());
        } catch (const std::exception& e) {
            std::cerr << "[Database] Upgrade backfill totals failed: " << e.what() << "\n";
            return 0;
        }
    }

    int SessionRepository::BackfillSessionsChunk(sqlite::Connection& db, int chunkSize, bool& outMoreRemaining, int& outLinked,
                                                 const std::string& preferredAccount,
                                                 const std::vector<std::string>& activeSessionGuids) {
        outMoreRemaining = false;
        outLinked = 0;
        if (!db.IsOpen()) return 0;
        if (chunkSize <= 0) chunkSize = 500;

        std::unordered_set<std::string> activeGuidsSet(activeSessionGuids.begin(), activeSessionGuids.end());

        struct UnlinkedMatch {
            int64_t id = 0;
            int64_t endedAtUnix = 0;
            std::string matchGuid;
            std::string account;
            std::string generation;
        };
        std::vector<UnlinkedMatch> chunk;
        try {
            const char* mSql = R"(
            SELECT Matches.id, CAST(strftime('%s', Matches.timestamp) AS INTEGER), COALESCE(Matches.match_guid, ''),
                   Matches.rating_generation, Matches.rating_owner
            FROM Matches
            WHERE Matches.session_id IS NULL
              AND COALESCE(Matches.result_pending, 0) = 0
              AND EXISTS (
                  SELECT 1 FROM MatchPlayers mp
                  WHERE mp.match_id = Matches.id
                    AND COALESCE(mp.is_opponent, 0) = 0
                    AND mp.primary_id IS NOT NULL
                    AND mp.primary_id != ''
                    AND mp.primary_id NOT LIKE 'Unknown|%'
              )
            ORDER BY Matches.timestamp ASC, Matches.id ASC;
        )";
            sqlite::Statement mStmt(db, mSql);
            while (mStmt.Step()) {
                UnlinkedMatch um;
                um.id = mStmt.Get<int64_t>(0);
                um.endedAtUnix = mStmt.Get<int64_t>(1);
                um.matchGuid = mStmt.Get<std::string>(2);
                um.generation = mStmt.Get<std::string>(3);
                um.account = mStmt.Get<std::string>(4);
                if (!um.matchGuid.empty() && activeGuidsSet.count(um.matchGuid) > 0) {
                    continue;
                }
                chunk.push_back(std::move(um));
                if (chunk.size() > static_cast<size_t>(chunkSize)) break;
            }
        } catch (...) {
        }

        if (chunk.size() > static_cast<size_t>(chunkSize)) {
            outMoreRemaining = true;
            chunk.resize(static_cast<size_t>(chunkSize));
        }
        if (chunk.empty()) return 0;

        std::unordered_map<std::string, int> playerNonOpponentCounts;
        try {
            const char* freqSql = R"(
            SELECT primary_id, COUNT(DISTINCT match_id)
            FROM MatchPlayers
            WHERE COALESCE(is_opponent, 0) = 0
              AND primary_id IS NOT NULL
              AND primary_id != ''
              AND primary_id NOT LIKE 'Unknown|%'
            GROUP BY primary_id;
        )";
            sqlite::Statement freqStmt(db, freqSql);
            while (freqStmt.Step()) {
                playerNonOpponentCounts[freqStmt.Get<std::string>(0)] = freqStmt.Get<int>(1);
            }
        } catch (...) {
        }

        try {
            const char* pSql = R"(
            SELECT primary_id, id
            FROM MatchPlayers
            WHERE match_id = ?1
              AND COALESCE(is_opponent, 0) = 0
              AND primary_id IS NOT NULL
              AND primary_id != ''
              AND primary_id NOT LIKE 'Unknown|%'
            ORDER BY id ASC;
        )";
            sqlite::Statement pStmt(db, pSql);
            for (auto& um : chunk) {
                if (!um.generation.empty()) continue;
                pStmt.Reset();
                pStmt.Bind(1, um.id);
                std::string bestPid;
                int bestScore = -1;
                while (pStmt.Step()) {
                    const std::string pid = pStmt.Get<std::string>(0);
                    int score = playerNonOpponentCounts[pid];
                    if (!preferredAccount.empty() && pid == preferredAccount) score += 1'000'000;
                    if (score > bestScore) {
                        bestScore = score;
                        bestPid = pid;
                    }
                }
                um.account = std::move(bestPid);
            }
        } catch (...) {
        }

        try {
            sqlite::Transaction tx(db, sqlite::TransactionType::Immediate);

            std::map<std::string, std::vector<UnlinkedMatch>> byAccount;
            const char* liveOverlapSql = R"(
            SELECT id FROM Sessions
            WHERE account = ?1 AND source = 'live' AND rating_generation IS NULL AND ?2 BETWEEN started_at AND ended_at
            ORDER BY id DESC LIMIT 1;
        )";
            sqlite::Statement liveOverlapStmt(db, liveOverlapSql);
            sqlite::Statement setMatchSessionStmt(db, "UPDATE Matches SET session_id = ?1 WHERE id = ?2;");

            int linked = 0;
            const auto linkMatch = [&](int64_t sessionId, int64_t matchId) {
                setMatchSessionStmt.Reset();
                setMatchSessionStmt.Bind(1, sessionId);
                setMatchSessionStmt.Bind(2, matchId);
                setMatchSessionStmt.Execute();
                ++linked;
            };

            sqlite::Statement addNative(db, R"(
                INSERT INTO Sessions (account, started_at, ended_at, wins, losses, mmr_change_json, totals_json, source, rating_generation)
                VALUES (?1, ?2, ?2, 0, 0, '{}', '{}', 'backfill', ?3);
            )");
            std::unordered_set<std::string> processed;
            int sessionsCreated = 0;
            for (auto& um : chunk) {
                if (um.account.empty()) continue;
                if (!um.generation.empty()) {
                    if (!processed.insert(um.generation).second) continue;
                    auto target = ExactSession(db, um.generation);
                    if (target == 0) {
                        addNative.Reset();
                        addNative.Bind(1, um.account);
                        addNative.Bind(2, um.endedAtUnix);
                        addNative.Bind(3, um.generation);
                        addNative.Execute();
                        target = db.LastInsertRowId();
                        ++sessionsCreated;
                    }
                    linked += LinkNativeMatches(db, target, um.generation);
                    if (!RecomputeBackfillSession(db, target, um.account))
                        throw std::runtime_error("Could not reconstruct native session");
                    continue;
                }
                int64_t overlappingLiveId = 0;
                liveOverlapStmt.Reset();
                liveOverlapStmt.Bind(1, um.account);
                liveOverlapStmt.Bind(2, um.endedAtUnix);
                if (liveOverlapStmt.Step()) {
                    overlappingLiveId = liveOverlapStmt.Get<int64_t>(0);
                }
                if (overlappingLiveId > 0) {
                    linkMatch(overlappingLiveId, um.id);
                    RefreshMixedRating(db, overlappingLiveId);
                    continue;
                }
                byAccount[um.account].push_back(std::move(um));
            }

            const char* prevBackfillSql = R"(
            SELECT id, COALESCE(ended_at, 0)
            FROM Sessions
            WHERE account = ?1 AND source = 'backfill' AND rating_generation IS NULL AND COALESCE(ended_at, 0) <= ?2
            ORDER BY ended_at DESC, id DESC
            LIMIT 1;
        )";
            sqlite::Statement prevBackfillStmt(db, prevBackfillSql);

            const char* insertSessSql = R"(
            INSERT INTO Sessions (account, started_at, ended_at, wins, losses, mmr_change_json, totals_json, source)
            VALUES (?1, ?2, ?3, 0, 0, '{}', '{}', 'backfill');
        )";
            sqlite::Statement insertSessStmt(db, insertSessSql);

            for (const auto& [account, matches] : byAccount) {
                std::vector<int64_t> timestamps;
                timestamps.reserve(matches.size());
                for (const auto& m : matches)
                    timestamps.push_back(m.endedAtUnix);

                const std::vector<Insights::SessionSlice> slices = Insights::GroupSessionTimestamps(timestamps);
                for (size_t sliceIdx = 0; sliceIdx < slices.size(); ++sliceIdx) {
                    const auto& slice = slices[sliceIdx];
                    int64_t targetSessionId = 0;

                    if (sliceIdx == 0) {
                        prevBackfillStmt.Reset();
                        prevBackfillStmt.Bind(1, account);
                        prevBackfillStmt.Bind(2, slice.startedAtUnix);
                        if (prevBackfillStmt.Step()) {
                            const int64_t prevId = prevBackfillStmt.Get<int64_t>(0);
                            const int64_t prevEnded = prevBackfillStmt.Get<int64_t>(1);
                            if (prevEnded > 0 && !Insights::StartsNewSession(prevEnded, slice.startedAtUnix, true)) {
                                targetSessionId = prevId;
                            }
                        }
                    }

                    if (targetSessionId <= 0) {
                        insertSessStmt.Reset();
                        insertSessStmt.Bind(1, account);
                        insertSessStmt.Bind(2, slice.startedAtUnix);
                        insertSessStmt.Bind(3, slice.endedAtUnix);
                        insertSessStmt.Execute();
                        targetSessionId = db.LastInsertRowId();
                        ++sessionsCreated;
                    }

                    for (size_t idx = slice.beginIndex; idx < slice.endIndex; ++idx) {
                        linkMatch(targetSessionId, matches[idx].id);
                    }
                    (void)RecomputeBackfillSession(db, targetSessionId, account);
                }
            }

            tx.Commit();
            outLinked = linked;
            return sessionsCreated;
        } catch (const std::exception& e) {
            std::cerr << "[Database] Session backfill failed: " << e.what() << "\n";
            return 0;
        }
    }

    namespace {
        void ReadSessionRecap(sqlite::Connection& db, sqlite::Statement& stmt, SessionRecap& recap) {
            recap.valid = true;
            recap.id = stmt.Get<int64_t>(0);
            recap.account = stmt.Get<std::string>(1);
            recap.mmrOwnerPrimaryId = recap.account;
            recap.startedAtUnix = stmt.Get<int64_t>(2);
            recap.endedAtUnix = stmt.Get<int64_t>(3);
            const int wins = stmt.Get<int>(4);
            const int losses = stmt.Get<int>(5);
            const std::string mmrJsonStr = stmt.Get<std::string>(6);
            const std::string totalsJsonStr = stmt.Get<std::string>(7);
            recap.source = stmt.Get<std::string>(8);
            ParseSessionRecapJson(mmrJsonStr, totalsJsonStr, recap);
            recap.ratingGeneration = stmt.Get<std::string>(9);
            const auto totals = Json::parse(totalsJsonStr, nullptr, false);
            const bool unversioned = !totals.is_object() || !totals.contains("ratingLedgerVersion");
            const bool storedMixed = totals.is_object() && totals.contains("ratingIncludesLegacy") &&
                                     totals["ratingIncludesLegacy"].is_boolean();
            if (storedMixed) {
                recap.ratingIncludesLegacy = totals["ratingIncludesLegacy"].get<bool>();
            } else if (unversioned && recap.ratingGeneration.empty()) {
                recap.ratingIncludesLegacy = recap.HasKnownMmrChange();
            } else if (!recap.ratingGeneration.empty()) {
                ReadRatingMembership(db, totals, recap);
            }
            recap.totals.wins = wins;
            recap.totals.losses = losses;
        }
    } // namespace

    std::vector<SessionRecap> SessionRepository::ListSessions(sqlite::Connection& db, const std::string& account, int offset, int limit) {
        std::vector<SessionRecap> out;
        if (account.empty() || !db.IsOpen()) return out;

        const int clampedOffset = (std::max)(0, offset);
        const int clampedLimit = limit <= 0 ? 50 : limit;

        const char* sql = R"(
        SELECT id, account, COALESCE(started_at, 0), COALESCE(ended_at, 0),
               COALESCE(wins, 0), COALESCE(losses, 0),
               COALESCE(mmr_change_json, '{}'), COALESCE(totals_json, '{}'),
               COALESCE(source, 'live'), rating_generation
        FROM Sessions
        WHERE account = ?1
        ORDER BY ended_at DESC, id DESC
        LIMIT ?2 OFFSET ?3;
    )";

        sqlite::Statement stmt(db, sql);
        stmt.Bind(1, account);
        stmt.Bind(2, clampedLimit);
        stmt.Bind(3, clampedOffset);

        while (stmt.Step()) {
            SessionRecap recap;
            ReadSessionRecap(db, stmt, recap);
            out.push_back(std::move(recap));
        }
        return out;
    }

    SessionRecap SessionRepository::GetSession(sqlite::Connection& db, int64_t id) {
        SessionRecap recap;
        if (id <= 0 || !db.IsOpen()) return recap;

        const char* sql = R"(
        SELECT id, account, COALESCE(started_at, 0), COALESCE(ended_at, 0),
               COALESCE(wins, 0), COALESCE(losses, 0),
               COALESCE(mmr_change_json, '{}'), COALESCE(totals_json, '{}'),
               COALESCE(source, 'live'), rating_generation
        FROM Sessions
        WHERE id = ?1
        LIMIT 1;
    )";

        try {
            sqlite::Statement stmt(db, sql);
            stmt.Bind(1, id);
            if (stmt.Step()) {
                ReadSessionRecap(db, stmt, recap);
            }
        } catch (const std::exception& e) {
            std::cerr << "[Database] GetSession failed: " << e.what() << "\n";
        }
        return recap;
    }

} // namespace database::repository
