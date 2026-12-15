#include "SeasonRepository.hpp"
#include "MatchRatingAttributions.hpp"
#include "core/game/RankTiers.hpp"
#include "core/accounts/TrackedAccounts.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "core/game/MatchAnalytics.hpp"
#include "core/game/SeasonWrapped.hpp"
#include "database/sqlite/Statement.hpp"
#include "database/sqlite/Transaction.hpp"
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>
#include <algorithm>
#include <iostream>
#include <limits>
#include <map>
#include <utility>

namespace database::repository {
    namespace {
        struct TimedRating {
            int64_t time;
            int mmr;
        };

        struct SeasonTrack {
            bool hasLegacy = false;
            bool hasNative = false;
            bool broken = false;
            std::optional<TimedRating> firstLegacy;
            std::optional<TimedRating> lastLegacy;
            size_t legacySamples = 0;
            bool hasLegacyRating = false;
            std::optional<std::string> segment;
            std::optional<int64_t> ordinal;
            std::optional<RatingSide> first;
            std::optional<RatingSide> last;
            int64_t matches = 0;

            void AddLegacy(int64_t time, int mmr) {
                ++legacySamples;
                if (!firstLegacy || time < firstLegacy->time) firstLegacy = TimedRating{time, mmr};
                if (!lastLegacy || time >= lastLegacy->time) lastLegacy = TimedRating{time, mmr};
            }

            bool AddNative(const std::optional<MatchRatingAttribution>& rating, std::string_view key) {
                hasNative = true;
                if (!rating || rating->ratingKey != key || !rating->segment || !rating->ordinal ||
                    rating->coverage != RatingCoverage::Covered ||
                    (segment && (*segment != *rating->segment || *rating->ordinal - *ordinal != 1))) {
                    broken = true;
                    return false;
                }
                const bool sharedPre = last && last->state == RatingSideState::Observed &&
                                       rating->pre.state == RatingSideState::Observed &&
                                       last->mmr == rating->pre.mmr && last->evidence->count == rating->pre.evidence->count;
                if (last && last->state == RatingSideState::Observed &&
                    rating->pre.state == RatingSideState::Observed && !sharedPre) broken = true;
                if (!segment) {
                    segment = rating->segment;
                    first = rating->pre;
                }
                ordinal = rating->ordinal;
                ++matches;
                for (const auto* side : {&rating->pre, &rating->post}) {
                    if (side->state == RatingSideState::Observed && first->evidence &&
                        (side->evidence->source != first->evidence->source || side->evidence->scope != first->evidence->scope ||
                         (side->evidence->count && first->evidence->count &&
                          *side->evidence->count - *first->evidence->count != matches - (side == &rating->pre ? 1 : 0))))
                        broken = true;
                }
                last = rating->post;
                return sharedPre;
            }

            std::optional<int> Change() const {
                if (!hasNative) {
                    if (!hasLegacy) return {};
                    return firstLegacy ? lastLegacy->mmr - firstLegacy->mmr : 0;
                }
                if (broken || !first || !last || first->state != RatingSideState::Observed ||
                    last->state != RatingSideState::Observed || !first->evidence->count || !last->evidence->count ||
                    *last->evidence->count - *first->evidence->count != matches) return {};
                return *last->mmr - *first->mmr;
            }
        };
    }

    bool SeasonRepository::UpsertSeasons(sqlite::Connection& db, const std::vector<SeasonRecord>& seasons) {
        if (!db.IsOpen()) return false;
        try {
            sqlite::Transaction tx(db, sqlite::TransactionType::Immediate);
            sqlite::Statement stmt(db, R"(
            INSERT INTO Seasons(season, starts_at, ends_at, source) VALUES(?1, ?2, ?3, ?4)
            ON CONFLICT(season) DO UPDATE SET starts_at=excluded.starts_at,
                ends_at=excluded.ends_at, source=excluded.source, updated_at=unixepoch()
            WHERE excluded.source != 'observed' OR Seasons.source = 'observed';
        )");
            for (const auto& season : seasons) {
                if (season.season <= 0 || season.startsAt <= 0 || season.endsAt < season.startsAt) return false;
                stmt.Reset();
                stmt.Bind(1, season.season);
                stmt.Bind(2, season.startsAt);
                stmt.Bind(3, season.endsAt);
                stmt.Bind(4, season.source);
                stmt.Execute();
            }
            tx.Commit();
            return true;
        } catch (const std::exception& e) {
            std::cerr << "[Database] UpsertSeasons failed: " << e.what() << "\n";
            return false;
        }
    }

    std::vector<SeasonRecord> SeasonRepository::GetSeasons(sqlite::Connection& db) {
        std::vector<SeasonRecord> result;
        if (!db.IsOpen()) return result;
        try {
            sqlite::Statement stmt(db, "SELECT season, starts_at, ends_at, source FROM Seasons ORDER BY starts_at DESC, season DESC;");
            while (stmt.Step())
                result.push_back({stmt.Get<int>(0), stmt.Get<int64_t>(1), stmt.Get<int64_t>(2), stmt.Get<std::string>(3)});
        } catch (const std::exception& e) {
            std::cerr << "[Database] GetSeasons failed: " << e.what() << "\n";
        }
        return result;
    }

    SeasonRepository::ObserveOutcome SeasonRepository::ObserveRankedSeason(sqlite::Connection& db, const std::string& primaryId,
                                                                           const std::string& playlistKey, int matchesPlayed, int64_t observedAt) {
        if (primaryId.empty() || !TrackedAccounts::IsSupportedPlaylistKey(playlistKey) ||
            playlistKey == "casual" || playlistKey == "t" || matchesPlayed < 0 || observedAt <= 0 || !db.IsOpen())
            return ObserveOutcome::Failed;
        try {
            sqlite::Transaction tx(db, sqlite::TransactionType::Immediate);
            bool insertedSeason = false;
            sqlite::Statement previous(db, "SELECT matches_played, observed_at FROM RankedSeasonObservation WHERE primary_id=?1 AND playlist_key=?2;");
            previous.Bind(1, primaryId);
            previous.Bind(2, playlistKey);
            if (previous.Step()) {
                const int oldMatches = previous.Get<int>(0);
                const int64_t oldAt = previous.Get<int64_t>(1);
                if (observedAt <= oldAt) return ObserveOutcome::CalendarUnchanged;
                if (matchesPlayed < oldMatches) {
                    sqlite::Statement latest(db, "SELECT season, starts_at, ends_at FROM Seasons WHERE starts_at<=?1 ORDER BY starts_at DESC, season DESC LIMIT 1;");
                    latest.Bind(1, observedAt);
                    if (latest.Step() && oldAt >= latest.Get<int64_t>(1)) {
                        sqlite::Statement insert(db, "INSERT OR IGNORE INTO Seasons(season, starts_at, ends_at, source) VALUES(?1, ?2, ?2, 'observed');");
                        insert.Bind(1, latest.Get<int>(0) + 1);
                        insert.Bind(2, observedAt);
                        insert.Execute();
                        insertedSeason = db.Changes() > 0;
                    }
                }
            }
            sqlite::Statement save(db, R"(
            INSERT INTO RankedSeasonObservation(primary_id, playlist_key, matches_played, observed_at)
            VALUES(?1, ?2, ?3, ?4) ON CONFLICT(primary_id, playlist_key) DO UPDATE SET
            matches_played=excluded.matches_played, observed_at=excluded.observed_at;
        )");
            save.Bind(1, primaryId);
            save.Bind(2, playlistKey);
            save.Bind(3, matchesPlayed);
            save.Bind(4, observedAt);
            save.Execute();
            tx.Commit();
            return insertedSeason ? ObserveOutcome::SeasonInserted : ObserveOutcome::CalendarUnchanged;
        } catch (const std::exception& e) {
            std::cerr << "[Database] ObserveRankedSeason failed: " << e.what() << "\n";
            return ObserveOutcome::Failed;
        }
    }

    bool SeasonRepository::SaveTrackedAccountRewards(sqlite::Connection& db, const std::string& primaryId, int season, int level, int wins, int64_t observedAt) {
        if (primaryId.empty() || season <= 0 || level < 0 || wins < 0 || observedAt <= 0) return false;
        if (!db.IsOpen()) return false;
        try {
            sqlite::Statement stmt(db, R"(
            INSERT INTO TrackedAccountRewards(primary_id, season, level, wins, observed_at) VALUES(?1, ?2, ?3, ?4, ?5)
            ON CONFLICT(primary_id, season) DO UPDATE SET level=excluded.level, wins=excluded.wins, observed_at=excluded.observed_at
            WHERE excluded.observed_at >= TrackedAccountRewards.observed_at;
        )");
            stmt.Bind(1, primaryId);
            stmt.Bind(2, season);
            stmt.Bind(3, level);
            stmt.Bind(4, wins);
            stmt.Bind(5, observedAt);
            stmt.Execute();
            return true;
        } catch (const std::exception& e) {
            std::cerr << "[Database] SaveTrackedAccountRewards failed: " << e.what() << "\n";
            return false;
        }
    }

    std::optional<TrackedAccountReward> SeasonRepository::GetTrackedAccountRewards(sqlite::Connection& db, const std::string& primaryId, int season) {
        if (!db.IsOpen()) return std::nullopt;
        try {
            sqlite::Statement stmt(db, "SELECT season, level, wins, observed_at FROM TrackedAccountRewards WHERE primary_id=?1 AND season=?2;");
            stmt.Bind(1, primaryId);
            stmt.Bind(2, season);
            if (stmt.Step()) return TrackedAccountReward{stmt.Get<int>(0), stmt.Get<int>(1), stmt.Get<int>(2), stmt.Get<int64_t>(3)};
        } catch (const std::exception& e) {
            std::cerr << "[Database] GetTrackedAccountRewards failed: " << e.what() << "\n";
        }
        return std::nullopt;
    }

    std::vector<SeasonSummary> SeasonRepository::GetSeasonSummaries(sqlite::Connection& db, const std::string& primaryId) {
        std::vector<SeasonSummary> result;
        // Pooled readers already have a read transaction.
        std::optional<sqlite::Transaction> tx;
        if (!db.IsOpen() || sqlite3_get_autocommit(db.Handle())) tx.emplace(db);
        {
            sqlite::Statement seasons(db, "SELECT season, starts_at, ends_at, source FROM Seasons ORDER BY starts_at DESC, season DESC;");
            while (seasons.Step()) {
                SeasonSummary summary;
                summary.season = {seasons.Get<int>(0), seasons.Get<int64_t>(1), seasons.Get<int64_t>(2), seasons.Get<std::string>(3)};
                if (primaryId.empty()) summary.totalMmrChange = 0;
                result.push_back(std::move(summary));
            }
            for (size_t i = 0; !primaryId.empty() && i < result.size(); ++i) {
                auto& summary = result[i];
                const int64_t end = i > 0 ? result[i - 1].season.startsAt
                                          : (summary.season.endsAt > summary.season.startsAt
                                                 ? summary.season.endsAt + 1
                                                 : std::numeric_limits<int64_t>::max());
                summary.endExclusive = end;
                std::map<std::string, SeasonTrack> ratings;
                auto updatePeak = [&](const std::string& key, int mmr, std::string_view rank = {}) {
                    if (auto row = summary.playlists.find(key); row != summary.playlists.end() && mmr > 0 &&
                                                                (mmr > row->second.peakMmr || (mmr == row->second.peakMmr && row->second.peakRank.empty()))) {
                        row->second.peakMmr = mmr;
                        row->second.peakRank = rank;
                    }
                    if (mmr <= 0 || mmr < summary.peakMmr ||
                        (mmr == summary.peakMmr && (!summary.peakRank.empty() || rank.empty()))) return;
                    summary.peakMmr = mmr;
                    summary.peakRank = rank;
                    summary.peakPlaylist = key;
                };
                const auto matchSql = std::string(R"(
                SELECT m.playlist_id, m.gamemode, m.win, CAST(strftime('%s',m.timestamp) AS INTEGER),
                       p.mmr, p.mmr_estimated, p.is_opponent, )") +
                                      kJoinedRatingColumns + R"(
                FROM Matches m JOIN MatchPlayers p ON p.id = (
                    SELECT MIN(id) FROM MatchPlayers WHERE match_id=m.id AND primary_id=?1
                )
                LEFT JOIN MatchRatingAttributions r ON r.player_row_id=p.id AND m.rating_generation IS NOT NULL
                WHERE COALESCE(m.result_pending,0)=0 AND m.win IS NOT NULL
                  AND CAST(strftime('%s',m.timestamp) AS INTEGER)>=?2
                  AND CAST(strftime('%s',m.timestamp) AS INTEGER)<?3
                ORDER BY m.timestamp, m.id;
            )";
                sqlite::Statement matches(db, matchSql);
                matches.Bind(1, primaryId);
                matches.Bind(2, summary.season.startsAt);
                matches.Bind(3, end);
                while (matches.Step()) {
                    summary.hasMatches = true;
                    std::string key;
                    if (!matches.IsNull(0)) {
                        const auto* info = PlaylistMetadata::Find(matches.Get<int>(0));
                        if (!info || info->playlistClass != PlaylistMetadata::PlaylistClass::Ranked) continue;
                        key = info->mmrKey;
                    } else {
                        key = matches.Get<std::string>(1);
                        if (!TrackedAccounts::IsSupportedPlaylistKey(key) || key == "casual" || key == "t") continue;
                    }
                    if (key.empty()) continue;
                    const bool won = (matches.Get<int>(2) != 0) != (matches.Get<int>(6) != 0);
                    auto& playlist = summary.playlists[key];
                    if (won) {
                        ++summary.wins;
                        ++playlist.wins;
                    } else {
                        ++summary.losses;
                        ++playlist.losses;
                    }
                    auto& track = ratings[key];
                    if (matches.IsNull(7)) {
                        track.hasLegacy = true;
                        if (matches.Get<int>(5) == 0 && matches.Get<int>(4) > 0) {
                            const int mmr = matches.Get<int>(4);
                            track.AddLegacy(matches.Get<int64_t>(3), mmr);
                            track.hasLegacyRating = true;
                            updatePeak(key, mmr);
                        }
                        continue;
                    }
                    const auto rating = MatchRatingAttributions::ReadJoined(matches, 7);
                    const bool sharedPre = track.AddNative(rating, key);
                    if (rating && rating->ratingKey == key) {
                        if (!sharedPre && rating->pre.state == RatingSideState::Observed)
                            updatePeak(key, *rating->pre.mmr);
                        if (rating->post.state == RatingSideState::Observed) {
                            track.AddLegacy(matches.Get<int64_t>(3), *rating->post.mmr);
                            updatePeak(key, *rating->post.mmr);
                        }
                    }
                }
                const bool hasNative = std::any_of(ratings.begin(), ratings.end(), [](const auto& entry) { return entry.second.hasNative; });
                const bool useLegacy = !hasNative || std::any_of(ratings.begin(), ratings.end(), [](const auto& entry) { return entry.second.hasLegacy; });
                if (!hasNative && summary.peakMmr > 0)
                    summary.peakRank = RankTiers::GetRankTierForPlaylistMmr(summary.peakPlaylist, summary.peakMmr);
                sqlite::Statement observed(db, R"(
                SELECT playlist_key, mmr, COALESCE(rank_tier,''), observed_at
                FROM TrackedAccountRankObservations WHERE primary_id=?1 AND observed_at>=?2 AND observed_at<?3
                ORDER BY observed_at, id;
            )");
                observed.Bind(1, primaryId);
                observed.Bind(2, summary.season.startsAt);
                observed.Bind(3, end);
                while (observed.Step()) {
                    const std::string key = observed.Get<std::string>(0);
                    if (!TrackedAccounts::IsSupportedPlaylistKey(key) || key == "casual" || key == "t") continue;
                    const int mmr = observed.Get<int>(1);
                    if (useLegacy) ratings[key].AddLegacy(observed.Get<int64_t>(3), mmr);
                    updatePeak(key, mmr, observed.Get<std::string>(2));
                }
                if (summary.peakMmr > 0 && summary.peakRank.empty()) {
                    summary.peakRank = RankTiers::GetRankTierForPlaylistMmr(summary.peakPlaylist, summary.peakMmr);
                }
                int totalChange = 0;
                bool complete = true;
                bool hasChange = false;
                for (const auto& [key, track] : ratings) {
                    if (useLegacy) {
                        if (auto row = summary.playlists.find(key); row != summary.playlists.end()) row->second.mmrChange = 0;
                        if (track.legacySamples >= 2) {
                            const int change = track.lastLegacy->mmr - track.firstLegacy->mmr;
                            summary.playlists[key].mmrChange = change;
                            totalChange += change;
                        }
                        if (auto row = summary.playlists.find(key); row != summary.playlists.end()) {
                            row->second.ratingIncludesLegacy = track.hasLegacyRating;
                            summary.ratingIncludesLegacy |= track.hasLegacyRating;
                        }
                        continue;
                    }
                    const auto change = track.Change();
                    summary.playlists.at(key).mmrChange = change;
                    if (!track.hasNative) continue;
                    complete &= change.has_value();
                    if (change) {
                        totalChange += *change;
                        hasChange = true;
                    }
                }
                if (useLegacy || (complete && hasChange)) summary.totalMmrChange = totalChange;
                const int games = summary.wins + summary.losses;
                if (games) summary.winRate = static_cast<double>(summary.wins) / games;
            }
        }
        if (tx) tx->Commit();
        return result;
    }

    std::optional<OmniStats::SeasonWrapped::Payload> SeasonRepository::GetWrappedPayload(sqlite::Connection& db, const std::string& primaryId, const SeasonSummary& summary) {
        if (!db.IsOpen() || primaryId.empty() || !summary.hasMatches) return {};
        namespace Wrapped = OmniStats::SeasonWrapped;
        std::optional<sqlite::Transaction> tx;
        if (sqlite3_get_autocommit(db.Handle())) tx.emplace(db);

        const std::string matchRows = R"(
            WITH season_matches AS (
                SELECT m.id, m.timestamp, me.team, COALESCE(me.is_opponent, 0) AS opposite, me.name,
                       (m.win != 0) != (COALESCE(me.is_opponent, 0) != 0) AS won
                FROM Matches m JOIN MatchPlayers me ON me.id = (
                    SELECT MIN(id) FROM MatchPlayers WHERE match_id=m.id AND primary_id=?1
                )
                WHERE COALESCE(m.result_pending, 0)=0 AND m.win IS NOT NULL
                  AND CAST(strftime('%s', m.timestamp) AS INTEGER)>=?2
                  AND CAST(strftime('%s', m.timestamp) AS INTEGER)<?3
            )
        )";
        const auto bindSeason = [&](sqlite::Statement& stmt) {
            stmt.Bind(1, primaryId);
            stmt.Bind(2, summary.season.startsAt);
            stmt.Bind(3, summary.endExclusive);
        };

        Wrapped::Totals totals;
        std::string name;
        {
            sqlite::Statement matches(db, matchRows + R"(
                SELECT m.won, m.name, ls.duration_seconds, s.goals, s.saves,
                       CASE WHEN json_valid(a.data) THEN json_object(
                           'v', json_extract(a.data, '$.v'), 'playSeconds', json_extract(a.data, '$.playSeconds'),
                           'players', json_extract(a.data, '$.players'), 'goals', json_extract(a.data, '$.goals')
                       ) END
                FROM season_matches m
                LEFT JOIN MatchLocalStats ls ON ls.match_id=m.id
                LEFT JOIN MatchPlayerStats s ON s.match_id=m.id AND s.primary_id=?1
                LEFT JOIN MatchAnalytics a ON a.match_id=m.id
                ORDER BY m.timestamp, m.id;
            )");
            bindSeason(matches);
            while (matches.Step()) {
                if (!matches.IsNull(1)) {
                    auto latestName = matches.Get<std::string>(1);
                    if (latestName.find_first_not_of(' ') != std::string::npos) name = std::move(latestName);
                }
                std::optional<MatchAnalytics> analytics;
                if (!matches.IsNull(5)) {
                    const auto json = nlohmann::json::parse(matches.Get<std::string>(5), nullptr, false);
                    if (!json.is_discarded()) analytics = MatchAnalyticsFromJson(json);
                }
                totals.AddMatch(matches.Get<bool>(0), matches.Get<double>(2), matches.Get<std::optional<int>>(3),
                                matches.Get<std::optional<int>>(4), analytics ? &*analytics : nullptr, primaryId);
            }
        }
        auto payload = std::move(totals).Finish();
        if (payload.matches == 0) return std::nullopt;
        payload.season = summary.season.season;
        payload.name = std::move(name);

        std::vector<std::pair<std::string_view, const SeasonPlaylistSummary*>> playlists;
        for (const auto& [key, stats] : summary.playlists)
            if (stats.wins + stats.losses > 0) playlists.emplace_back(key, &stats);
        const auto ordered = [](const auto& a, const auto& b) {
            const int aGames = a.second->wins + a.second->losses;
            const int bGames = b.second->wins + b.second->losses;
            return aGames != bGames ? aGames > bGames : a.first < b.first;
        };
        const auto count = std::min<size_t>(4, playlists.size());
        std::partial_sort(playlists.begin(), playlists.begin() + count, playlists.end(), ordered);
        for (size_t i = 0; i < count; ++i) {
            const auto& [key, stats] = playlists[i];
            const int mmr = stats->peakMmr;
            auto label = stats->peakRank;
            if (mmr > 0 && label.empty()) label = RankTiers::GetRankTierForPlaylistMmr(key, mmr);
            payload.playlists.push_back({std::string(key), mmr, std::move(label)});
        }

        if (payload.matches >= 10) {
            sqlite::Statement teammates(db, matchRows + R"(
                , teammates AS (
                    SELECT p.primary_id, p.name, m.won, m.timestamp, m.id
                    FROM season_matches m JOIN MatchPlayers p ON p.match_id=m.id
                    WHERE p.primary_id<>?1 AND p.primary_id<>'' AND p.primary_id NOT LIKE 'Unknown|%'
                      AND CASE WHEN p.team IN (0,1) AND m.team IN (0,1) THEN p.team=m.team
                               ELSE COALESCE(p.is_opponent, 0)=m.opposite END
                      AND p.id=(SELECT MIN(id) FROM MatchPlayers WHERE match_id=m.id AND primary_id=p.primary_id)
                ), named AS (
                    SELECT primary_id, won, FIRST_VALUE(name) OVER (
                        PARTITION BY primary_id
                        ORDER BY (COALESCE(TRIM(name),'')=''), timestamp DESC, id DESC
                    ) AS latest_name
                    FROM teammates
                )
                SELECT latest_name, SUM(won), COUNT(*)
                FROM named GROUP BY primary_id
                HAVING COUNT(*)>=10
                ORDER BY SUM(won) DESC, COUNT(*) DESC, primary_id
                LIMIT 1;
            )");
            bindSeason(teammates);
            if (teammates.Step())
                payload.teammate = Wrapped::Teammate{teammates.Get<std::string>(0), teammates.Get<int>(1), teammates.Get<int>(2)};
        }
        if (tx) tx->Commit();
        return payload;
    }

} // namespace database::repository
