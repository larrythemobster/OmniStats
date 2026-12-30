#include "HistoryRepository.hpp"
#include "MatchRatingAttributions.hpp"
#include "core/game/RankTiers.hpp"
#include "core/game/MatchAnalytics.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include <stdexcept>
#include "database/sqlite/Statement.hpp"
#include <string>
#include <string_view>
#include <vector>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <unordered_map>
#include <iostream>
#include <nlohmann/json.hpp>
#include <utility>
#include <variant>

namespace database::repository {

    namespace {

        std::string FormatPlaylistName(int playerCount) {
            if (playerCount <= 0) return "Unknown";
            if (playerCount <= 2) return "Duel";
            if (playerCount <= 4) return "Doubles";
            if (playerCount <= 6) return "Standard";
            if (playerCount <= 8) return "Chaos";
            return "Unknown";
        }

        std::string FormatMatchHistoryMode(const std::string& gamemode, int playerCount) {
            if (const auto* mode = PlaylistMetadata::FindRatingMode(gamemode); mode && mode->teamSize > 0) {
                return mode->historyLabel;
            }
            if (gamemode == "t") return "Tournament Match";
            return FormatPlaylistName(playerCount);
        }

        std::string DescribeMatchPlaylist(const sqlite::Statement& stmt, int gamemodeColumn, int playerCountColumn, int playlistIdColumn, bool& ranked) {
            if (!stmt.IsNull(playlistIdColumn)) {
                const int playlistId = stmt.Get<int>(playlistIdColumn);
                if (const auto* info = PlaylistMetadata::Find(playlistId)) {
                    ranked = info->playlistClass == PlaylistMetadata::PlaylistClass::Ranked ||
                             info->playlistClass == PlaylistMetadata::PlaylistClass::Tournament;
                    return info->playlistClass == PlaylistMetadata::PlaylistClass::Casual ? "Casual" : info->displayName;
                }
                ranked = false;
                return "Unknown Playlist (" + std::to_string(playlistId) + ")";
            }
            const std::string gamemode = stmt.Get<std::string>(gamemodeColumn);
            ranked = gamemode != "casual";
            return FormatMatchHistoryMode(gamemode, stmt.Get<int>(playerCountColumn));
        }

        std::string ToLowerAscii(std::string_view text) {
            std::string out(text);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            return out;
        }

        std::string EscapeLikePattern(std::string_view input) {
            std::string out;
            out.reserve(input.size() + 4);
            for (char c : input) {
                if (c == '%' || c == '_' || c == '\\') {
                    out.push_back('\\');
                }
                out.push_back(c);
            }
            return "%" + out + "%";
        }

        std::string PlatformFromPrimaryId(const std::string& primaryId) {
            const size_t sep = primaryId.find('|');
            if (sep == std::string::npos) return {};
            const std::string raw = primaryId.substr(0, sep);
            const std::string lower = ToLowerAscii(raw);
            if (lower.empty()) return {};
            if (lower == "epic" || lower == "epicgames") return "Epic";
            if (lower == "steam") return "Steam";
            if (lower.rfind("ps", 0) == 0 || lower == "playstation") return "PlayStation";
            if (lower.rfind("xb", 0) == 0) return "Xbox";
            if (lower == "switch" || lower == "nintendo") return "Nintendo";
            if (lower == "unknown" || lower == "bot") return "Bot";
            return raw;
        }

        std::string TierPlaylistKey(int playlistId, const std::string& gamemode) {
            if (PlaylistMetadata::HasAuthoritativeId(playlistId) && PlaylistMetadata::IsKnown(playlistId)) {
                const std::string key = PlaylistMetadata::MmrKey(playlistId);
                if (!key.empty()) return key;
            }
            return gamemode;
        }

        std::string NormalizeStatSeriesPlaylistFilter(const std::string& filter) {
            if (filter.empty() || filter == "all" || filter == "All" || filter == "best" || filter == "Best") {
                return "";
            }
            if (filter == "Duel") return "1v1";
            if (filter == "Doubles") return "2v2";
            if (filter == "Standard") return "3v3";
            if (filter == "Casual") return "casual";
            if (filter == "Tournament" || filter == "Tournament Match") return "t";
            if (filter == "Hoops") return "hoops";
            if (filter == "Rumble") return "rumble";
            if (filter == "Dropshot") return "dropshot";
            if (filter == "Snow Day") return "snowday";
            if (filter == "Heatseeker") return "heatseeker";
            return filter;
        }

        using BoundSqlParam = std::variant<std::string, int, int64_t>;

        void BindParams(sqlite::Statement& stmt, const std::vector<BoundSqlParam>& params) {
            int index = 1;
            for (const auto& param : params) {
                std::visit([&](const auto& value) { stmt.Bind(index, value); }, param);
                ++index;
            }
        }

        // Matches stores the recorder's side. Project the selected player's side before filtering or paging.
        constexpr auto kPlayerScoreline = R"(
            CASE WHEN me.is_opponent THEN m.their_score ELSE m.our_score END AS our_score,
            CASE WHEN me.is_opponent THEN m.our_score ELSE m.their_score END AS their_score,
            (m.win <> COALESCE(me.is_opponent, 0)) AS win
        )";
        constexpr auto kSameSide = R"(
            CASE WHEN me.team IN (0,1) AND p.team IN (0,1) THEN p.team = me.team
                 ELSE COALESCE(p.is_opponent, 0) = COALESCE(me.is_opponent, 0) END
        )";
        // Legacy saves put the local player first. Only that player's boost and other local counters were recorded.
        constexpr auto kRecorder = R"(
            (me.primary_id = COALESCE(m.rating_owner,
                (SELECT primary_id FROM MatchPlayers WHERE match_id = m.id ORDER BY id LIMIT 1))
             AND COALESCE(me.is_opponent, 0) = 0)
        )";

        constexpr auto kRatingJoin =
            " LEFT JOIN MatchRatingAttributions r ON r.player_row_id = me.id AND m.rating_generation IS NOT NULL ";
        constexpr auto kSavedMatchRatingJoin =
            " LEFT JOIN MatchRatingAttributions r ON r.player_row_id = MatchPlayers.id AND Matches.rating_generation IS NOT NULL ";

        std::string LegacyRatings(std::string_view accountParameter) {
            return std::string(R"(
                LegacyRatings AS MATERIALIZED (
                    SELECT me.id, LAG(me.mmr) OVER (
                        PARTITION BY m.gamemode
                        ORDER BY m.timestamp, m.id, me.id) AS previous_mmr
                    FROM MatchPlayers me JOIN Matches m ON m.id = me.match_id
            )") + kRatingJoin +
                   " WHERE me.primary_id = " + std::string(accountParameter) +
                   " AND COALESCE(m.result_pending, 0) = 0 AND r.player_row_id IS NULL)";
        }

        constexpr auto kPreviousLegacyMmr =
            " CASE WHEN r.player_row_id IS NULL THEN (SELECT previous_mmr FROM LegacyRatings WHERE id = me.id) END ";

        // Old builds saved an early-ended match with its pre-match rating and a placeholder result, and never
        // confirmed it after a restart. The change between the real ratings around such a run is shared out.
        struct LegacyEstimate {
            std::optional<int> previous;
            bool previousEstimated = false;
            std::optional<int> post;
            bool stuck = false;
            std::optional<bool> win;
        };
        using LegacyEstimates = std::unordered_map<int64_t, LegacyEstimate>;

        struct LegacyGameRow {
            int64_t id = 0;
            bool pending = false;
            bool win = false;
            int mmr = 0;
            bool estimated = false;
        };

        constexpr size_t kTypicalChangeSample = 10;

        std::optional<int> TypicalChange(const std::vector<LegacyGameRow>& rows, size_t open, size_t close) {
            const auto pairChange = [&](size_t at) -> std::optional<int> {
                const auto& a = rows[at - 1];
                const auto& b = rows[at];
                if (a.pending || b.pending || a.mmr <= 0 || b.mmr <= 0) return {};
                return std::abs(b.mmr - a.mmr);
            };
            const auto average = [](const std::vector<int>& changes) -> std::optional<int> {
                if (changes.empty()) return {};
                long long sum = 0;
                for (int change : changes)
                    sum += change;
                return (std::max)(1, static_cast<int>(std::lround(static_cast<double>(sum) / static_cast<double>(changes.size()))));
            };
            std::vector<int> changes;
            for (size_t at = open; at > 0 && changes.size() < kTypicalChangeSample; --at)
                if (const auto change = pairChange(at)) changes.push_back(*change);
            if (const auto before = average(changes)) return before;
            for (size_t at = close + 1; at < rows.size() && changes.size() < kTypicalChangeSample; ++at)
                if (const auto change = pairChange(at)) changes.push_back(*change);
            return average(changes);
        }

        void EstimateLegacyRun(const std::vector<LegacyGameRow>& rows, size_t first, size_t end, LegacyEstimates& out) {
            const auto unresolved = [&] {
                for (size_t at = first; at < end; ++at)
                    out[rows[at].id] = {.post = rows[at].mmr > 0 ? std::optional{rows[at].mmr} : std::nullopt, .stuck = true};
            };
            if (first == 0 || end == rows.size() || rows[first - 1].mmr <= 0 || rows[end].mmr <= 0) return unresolved();

            const auto& open = rows[first - 1];
            const auto& close = rows[end];
            const int total = close.mmr - open.mmr;
            const auto sign = [](bool win) { return win ? 1 : -1; };
            std::vector<int> changes;
            int resultSum = 0;
            for (size_t at = first; at <= end; ++at)
                resultSum += sign(rows[at].win);
            if (resultSum != 0 && static_cast<long long>(total) * resultSum > 0) {
                const double size = static_cast<double>(total) / resultSum;
                double cumulative = 0;
                long rounded = 0;
                for (size_t at = first; at <= end; ++at) {
                    cumulative += sign(rows[at].win) * size;
                    const long next = std::lround(cumulative);
                    changes.push_back(static_cast<int>(next - rounded));
                    rounded = next;
                }
            } else {
                // The placeholder result contradicts the ratings, so the confirmed game keeps a typical change.
                const auto typical = TypicalChange(rows, first - 1, end);
                if (!typical) return unresolved();
                const int closing = sign(close.win) * *typical;
                const double share = static_cast<double>(total - closing) / static_cast<double>(end - first);
                long rounded = 0;
                for (size_t at = first; at < end; ++at) {
                    const long next = std::lround(share * static_cast<double>(at - first + 1));
                    changes.push_back(static_cast<int>(next - rounded));
                    rounded = next;
                }
                changes.push_back(closing);
            }

            int running = open.mmr;
            for (size_t at = first; at < end; ++at) {
                const int change = changes[at - first];
                if (running + change <= 0) return unresolved();
                running += change;
            }
            running = open.mmr;
            for (size_t at = first; at < end; ++at) {
                const int change = changes[at - first];
                const std::optional<bool> win = change > 0 ? std::optional{true} : change < 0 ? std::optional{false}
                                                                                              : std::nullopt;
                out[rows[at].id] = {.previous = running, .previousEstimated = at != first, .post = running + change, .stuck = true, .win = win};
                running += change;
            }
            out[close.id] = {.previous = running, .previousEstimated = true, .post = close.mmr};
        }

        LegacyEstimates EstimateLegacyRuns(sqlite::Connection& db, std::string_view account) {
            LegacyEstimates out;
            {
                sqlite::Statement any(db, std::string("SELECT 1 FROM MatchPlayers me JOIN Matches m ON m.id = me.match_id ") +
                                              kRatingJoin +
                                              " WHERE me.primary_id = ?1 AND COALESCE(m.result_pending, 0) = 1 AND r.player_row_id IS NULL LIMIT 1;");
                any.Bind(1, account);
                if (!any.Step()) return out;
            }
            sqlite::Statement stmt(db, std::string("SELECT me.id, m.gamemode, COALESCE(m.result_pending, 0), m.win <> COALESCE(me.is_opponent, 0), "
                                                   "COALESCE(me.mmr, 0) FROM MatchPlayers me JOIN Matches m ON m.id = me.match_id ") +
                                           kRatingJoin +
                                           " WHERE me.primary_id = ?1 AND r.player_row_id IS NULL"
                                           " ORDER BY m.gamemode, m.timestamp, m.id, me.id;");
            stmt.Bind(1, account);
            std::vector<LegacyGameRow> rows;
            std::optional<std::string> mode;
            const auto flush = [&] {
                for (size_t at = 0; at < rows.size();) {
                    if (!rows[at].pending) {
                        ++at;
                        continue;
                    }
                    size_t end = at;
                    while (end < rows.size() && rows[end].pending)
                        ++end;
                    EstimateLegacyRun(rows, at, end, out);
                    at = end;
                }
                rows.clear();
            };
            bool started = false;
            while (stmt.Step()) {
                const auto rowMode = stmt.Get<std::optional<std::string>>(1);
                if (!started || rowMode != mode) {
                    flush();
                    mode = rowMode;
                    started = true;
                }
                rows.push_back({stmt.Get<int64_t>(0), stmt.Get<bool>(2), stmt.Get<int>(3) != 0, stmt.Get<int>(4)});
            }
            flush();
            return out;
        }

        std::string LegacyEstimateValues(const LegacyEstimates& estimates) {
            std::string sql = "LegacyEstimates(id, previous_mmr) AS (";
            bool any = false;
            for (const auto& [id, estimate] : estimates) {
                if (!estimate.previous) continue;
                sql += any ? ", (" : "VALUES (";
                sql += std::to_string(id) + ", " + std::to_string(*estimate.previous) + ")";
                any = true;
            }
            return sql + (any ? ")" : "SELECT NULL, NULL WHERE 0)");
        }

        HistoryRatingStatus SideStatus(const RatingSide& side) {
            if (side.state == RatingSideState::Estimated) return HistoryRatingStatus::Estimated;
            if (side.state == RatingSideState::Observed) return HistoryRatingStatus::Observed;
            return HistoryRatingStatus::Unknown;
        }

        template <typename Match>
        void SetNativeRating(Match& match, const MatchRatingAttribution& native) {
            match.mmrBefore = native.pre.mmr;
            match.mmrAfter = native.post.mmr;
            match.mmrBeforeStatus = SideStatus(native.pre);
            match.mmrAfterStatus = SideStatus(native.post);
            if (const auto delta = MatchRatingDelta(native)) {
                match.mmrDelta = delta->value;
                match.mmrDeltaStatus = delta->estimated ? HistoryRatingStatus::Estimated : HistoryRatingStatus::Observed;
            }
        }

        template <typename Match>
        void SetLegacyRating(Match& match, std::optional<int> previous, std::optional<int> current,
                             bool previousEstimated = false, bool currentEstimated = false) {
            const auto legacy = AdaptLegacyRating(previous, current);
            match.mmrBefore = legacy.before;
            match.mmrAfter = legacy.after;
            match.mmrBeforeStatus = previousEstimated ? HistoryRatingStatus::Estimated : HistoryRatingStatus::Legacy;
            match.mmrAfterStatus = currentEstimated ? HistoryRatingStatus::Estimated : HistoryRatingStatus::Legacy;
            if (legacy.delta) {
                match.mmrDelta = legacy.delta->value;
                match.mmrDeltaStatus = previousEstimated || currentEstimated ? HistoryRatingStatus::Estimated : HistoryRatingStatus::Legacy;
            }
        }

        template <typename Match>
        void SetMatchRating(Match& match, const sqlite::Statement& statement, int current, int previous, int rating) {
            if (statement.IsNull(rating)) {
                SetLegacyRating(match, statement.Get<std::optional<int>>(previous), statement.Get<std::optional<int>>(current));
            } else if (const auto native = MatchRatingAttributions::ReadJoined(statement, rating)) {
                SetNativeRating(match, *native);
            }
        }

        template <typename Match>
        void ApplyLegacyEstimate(Match& match, const LegacyEstimate& estimate) {
            const auto estimated = HistoryRatingStatus::Estimated;
            match.mmrBefore = estimate.previous;
            match.mmrBeforeStatus = estimate.previousEstimated ? estimated : HistoryRatingStatus::Legacy;
            match.mmrAfter = estimate.post;
            match.mmrAfterStatus = estimate.stuck ? estimated : HistoryRatingStatus::Legacy;
            match.mmrDelta.reset();
            match.mmrDeltaStatus = HistoryRatingStatus::Unknown;
            if (estimate.previous && estimate.post) {
                match.mmrDelta = *estimate.post - *estimate.previous;
                match.mmrDeltaStatus = estimated;
            }
        }

        template <typename Match>
        void ApplyLegacyEstimate(Match& match, const LegacyEstimates& estimates, int64_t playerRowId) {
            if (const auto found = estimates.find(playerRowId); found != estimates.end()) ApplyLegacyEstimate(match, found->second);
        }

    } // namespace

    int HistoryRepository::GetSchemaVersion(sqlite::Connection& db) {
        if (!db.IsOpen()) return 0;
        return db.UserVersion();
    }

    LifetimeMmrSeries HistoryRepository::ProjectLifetimeHistory(std::vector<LifetimeMmrRecord> records, std::string_view playlist) {
        LifetimeMmrSeries result;
        result.records = std::move(records);
        const auto* mode = PlaylistMetadata::FindRatingMode(playlist);
        const bool filtered = mode && mode->category != MmrCategory::Best;
        const LifetimeMmrRecord* previous = nullptr;
        const LifetimeMmrRecord* lastPlotted = nullptr;
        bool previousStuck = false;
        const auto isLegacy = [](const LifetimeMmrRecord& record) {
            return record.status == HistoryRatingStatus::Legacy || record.legacyPending;
        };
        for (const auto& record : result.records) {
            if (filtered && record.key != playlist) continue;
            if (record.pending || !record.post || *record.post <= 0) {
                if (!isLegacy(record)) previous = nullptr;
                continue;
            }
            const bool legacy = isLegacy(record);
            const bool continuous = previous && previous->key == record.key &&
                                    ((legacy && isLegacy(*previous)) ||
                                     (record.rating && previous->rating && record.rating->segment && record.rating->ordinal &&
                                      previous->rating->ordinal && record.rating->segment == previous->rating->segment &&
                                      *record.rating->ordinal == *previous->rating->ordinal + 1 &&
                                      record.rating->pre.mmr == previous->post &&
                                      record.rating->coverage != RatingCoverage::ClosedGap &&
                                      previous->rating->coverage != RatingCoverage::ClosedGap));
            const bool estimated = record.status == HistoryRatingStatus::Estimated ||
                                   (record.status == HistoryRatingStatus::Legacy && record.legacyEstimated);
            const auto mmr = static_cast<float>(*record.post);
            if (continuous && !record.legacyPending && !previousStuck && result.ratings.back() == mmr) {
                if (result.estimated.back() && !estimated) {
                    result.estimated.back() = false;
                    result.timestamps.back() = record.endedAtUnixMs / 1000;
                    result.deltas.back() = record.delta;
                    result.statuses.back() = record.status;
                }
            } else {
                result.timestamps.push_back(record.endedAtUnixMs / 1000);
                result.ratings.push_back(mmr);
                result.estimated.push_back(estimated);
                result.deltas.push_back(record.delta);
                result.statuses.push_back(record.status);
                result.legacy.push_back(legacy);
                result.breakBefore.push_back(!lastPlotted || lastPlotted->key != record.key);
            }
            previous = lastPlotted = &record;
            previousStuck = record.legacyPending;
        }
        return result;
    }

    LifetimeMmrSeries HistoryRepository::GetLifetimeMmrHistory(sqlite::Connection& db, std::string_view primaryId, std::string_view playlist) {
        if (primaryId.empty()) return {};
        const auto estimates = EstimateLegacyRuns(db, primaryId);
        const auto sql = "WITH " + LegacyRatings("?1") + R"(
        SELECT CAST(ROUND(unixepoch(Matches.timestamp, 'subsec') * 1000) AS INTEGER), MatchPlayers.mmr,
               COALESCE(MatchPlayers.mmr_estimated, 0), )" +
                         kJoinedRatingColumns + R"(, Matches.id, Matches.match_guid, Matches.gamemode,
               COALESCE(Matches.result_pending, 0),
               CASE WHEN r.player_row_id IS NULL THEN (SELECT previous_mmr FROM LegacyRatings WHERE id = MatchPlayers.id) END,
               Matches.win, MatchPlayers.id
        FROM MatchPlayers
        JOIN Matches ON MatchPlayers.match_id = Matches.id
    )" + kSavedMatchRatingJoin +
                         R"(
        WHERE MatchPlayers.primary_id = ?1
        ORDER BY Matches.timestamp ASC, Matches.id ASC, MatchPlayers.id ASC;
    )";
        sqlite::Statement stmt(db, sql);
        stmt.Bind(1, primaryId);
        std::vector<LifetimeMmrRecord> records;
        while (stmt.Step()) {
            LifetimeMmrRecord record;
            record.endedAtUnixMs = stmt.Get<int64_t>(0);
            record.matchId = stmt.Get<int64_t>(15);
            record.guid = stmt.Get<std::string>(16);
            record.key = stmt.Get<std::string>(17);
            if (stmt.IsNull(3)) {
                const auto legacy = AdaptLegacyRating(stmt.Get<std::optional<int>>(19), stmt.Get<std::optional<int>>(1));
                record.post = legacy.after;
                record.status = HistoryRatingStatus::Legacy;
                record.legacyEstimated = stmt.Get<bool>(2);
                record.delta = {legacy.delta ? std::optional{legacy.delta->value} : std::nullopt, HistoryRatingStatus::Legacy};
                if (const auto found = estimates.find(stmt.Get<int64_t>(21)); found != estimates.end()) {
                    MatchRow rating;
                    ApplyLegacyEstimate(rating, found->second);
                    record.post = rating.mmrAfter;
                    record.status = rating.mmrAfterStatus;
                    record.legacyPending = found->second.stuck;
                    record.delta = {rating.mmrDelta, rating.mmrDeltaStatus};
                }
            } else {
                record.pending = stmt.Get<bool>(18) || stmt.IsNull(20);
                if (const auto rating = MatchRatingAttributions::ReadJoined(stmt, 3)) ProjectLifetimeRating(record, *rating);
            }
            records.push_back(std::move(record));
        }
        return ProjectLifetimeHistory(std::move(records), playlist);
    }

    void HistoryRepository::ProjectLifetimeRating(LifetimeMmrRecord& record, const MatchRatingAttribution& rating) {
        record.key = rating.ratingKey;
        record.rating = rating;
        record.post = rating.post.mmr;
        record.status = SideStatus(rating.post);
        record.legacyEstimated = false;
        record.delta = {};
        if (const auto change = MatchRatingDelta(rating))
            record.delta = {change->value, change->estimated ? HistoryRatingStatus::Estimated : HistoryRatingStatus::Observed};
    }

    void HistoryRepository::ProjectRecentRating(SessionMatchSummary& match, const MatchRatingAttribution& native) {
        MatchRow rating;
        SetNativeRating(rating, native);
        match.mmr = rating.mmrAfter.value_or(0);
        match.mmrStatus = rating.mmrAfterStatus;
        match.mmrEstimated = rating.mmrAfterStatus == HistoryRatingStatus::Estimated;
        match.mmrDelta = rating.mmrDelta;
        match.mmrDeltaStatus = rating.mmrDeltaStatus;
    }

    std::vector<SessionMatchSummary> HistoryRepository::GetRecentMatchHistory(sqlite::Connection& db, std::string_view primaryId, int limit, bool confirmedOnly) {
        std::vector<SessionMatchSummary> matches;
        if (primaryId.empty()) return matches;

        if (limit <= 0) limit = kPreviousGamesDefaultLimit;
        limit = std::clamp(limit, 10, 2 * kPreviousGamesMaxLimit);

        const auto estimates = EstimateLegacyRuns(db, primaryId);
        const auto sql = "WITH " + LegacyRatings("?1") + " SELECT " + kPlayerScoreline + R"(, m.gamemode, m.player_count,
               strftime('%s', m.timestamp), COALESCE(me.mmr, 0), m.match_guid, m.playlist_id,
               COALESCE(me.mmr_estimated, 0), m.id, )" +
                         kPreviousLegacyMmr + ", " +
                         kJoinedRatingColumns + R"(,
               COALESCE(m.result_pending, 0), CAST(ROUND(unixepoch(m.timestamp, 'subsec') * 1000) AS INTEGER), me.id
        FROM Matches m
        CROSS JOIN MatchPlayers me ON me.match_id = m.id AND me.primary_id = ?1
    )" + kRatingJoin +
                         R"(
        WHERE (?3 = 0 OR COALESCE(m.result_pending, 0) = 0)
        ORDER BY m.timestamp DESC, m.id DESC
        LIMIT ?2;
    )";

        sqlite::Statement stmt(db, sql);
        stmt.Bind(1, primaryId);
        stmt.Bind(2, limit);
        stmt.Bind(3, confirmedOnly ? 1 : 0);

        while (stmt.Step()) {
            SessionMatchSummary summary;
            summary.matchId = stmt.Get<int64_t>(10);
            summary.mode = DescribeMatchPlaylist(stmt, 3, 4, 8, summary.ranked);
            summary.matchGuid = stmt.Get<std::string>(7);
            summary.ourScore = stmt.Get<int>(0);
            summary.theirScore = stmt.Get<int>(1);
            const bool storedPending = stmt.Get<bool>(24);
            summary.pendingTrackerConfirmation = storedPending && !stmt.IsNull(12);
            summary.account = primaryId;
            summary.nativeRating = MatchRatingAttributions::ReadJoined(stmt, 12);
            if (!summary.pendingTrackerConfirmation) {
                MatchRow rating;
                SetMatchRating(rating, stmt, 6, 11, 12);
                summary.win = stmt.Get<int>(2) != 0;
                if (const auto found = estimates.find(stmt.Get<int64_t>(26)); found != estimates.end()) {
                    ApplyLegacyEstimate(rating, found->second);
                    summary.win = found->second.win.value_or(summary.win);
                }
                summary.mmr = rating.mmrAfter.value_or(0);
                summary.mmrStatus = rating.mmrAfterStatus;
                summary.mmrEstimated = rating.mmrAfterStatus == HistoryRatingStatus::Legacy ? stmt.Get<int>(9) != 0
                                                                                            : rating.mmrAfterStatus == HistoryRatingStatus::Estimated;
                summary.mmrDelta = rating.mmrDelta;
                summary.mmrDeltaStatus = rating.mmrDeltaStatus;
            }
            summary.endedAtUnix = stmt.Get<int64_t>(5);
            summary.endedAtUnixMs = stmt.Get<int64_t>(25);
            matches.push_back(std::move(summary));
        }
        return matches;
    }

    Tournaments::BracketResult HistoryRepository::GetTournamentBracketResult(sqlite::Connection& db, const std::string& primaryId,
                                                                             int64_t startUnix, int64_t secondChanceUnix,
                                                                             std::string_view observedMatchGuid) {
        using Tournaments::BracketResult;
        if (primaryId.empty()) return BracketResult::Unknown;
        sqlite::Statement stmt(db, R"(
            SELECT m.win, COALESCE(m.result_pending, 0), m.match_guid = ?5
            FROM Matches m
            WHERE m.playlist_id = ?1
              AND m.timestamp >= datetime(?2, 'unixepoch') AND m.timestamp < datetime(?3, 'unixepoch')
              AND EXISTS (SELECT 1 FROM MatchPlayers p WHERE p.match_id = m.id AND p.primary_id = ?4 AND p.is_opponent = 0)
        )");
        stmt.Bind(1, Tournaments::kOfficialTournamentPlaylist);
        stmt.Bind(2, startUnix);
        stmt.Bind(3, secondChanceUnix);
        stmt.Bind(4, primaryId);
        stmt.Bind(5, observedMatchGuid);
        bool lost = false;
        bool pending = false;
        bool observed = observedMatchGuid.empty();
        while (stmt.Step()) {
            observed |= stmt.Get<int>(2) != 0;
            if (stmt.Get<int>(1) != 0 || stmt.IsNull(0))
                pending = true;
            else if (stmt.Get<int>(0) != 0)
                return BracketResult::Advanced;
            else
                lost = true;
        }
        if (pending || !observed) return BracketResult::Unknown;
        return lost ? BracketResult::Lost : BracketResult::NoMatch;
    }

    std::optional<std::vector<PersonRecord>> HistoryRepository::QueryEncounterRecords(sqlite::Connection& db, const std::string& account,
                                                                                      const std::string& onlyPlayer,
                                                                                      int64_t excludeMatchId) {
        if (!db.IsOpen() || account.empty()) return std::nullopt;

        // Imported rows are pre-aggregated per playlist, so match rows are reduced to the same 0/1 columns before summing.
        std::string sql = R"(
        SELECT pid, name, SUM(ww), SUM(wl), SUM(aw), SUM(al), MAX(ts), SUM(undecided)
        FROM (
            SELECT pid, name,
                   CASE WHEN against = 0 AND won = 1 THEN 1 ELSE 0 END AS ww,
                   CASE WHEN against = 0 AND won = 0 THEN 1 ELSE 0 END AS wl,
                   CASE WHEN against = 1 AND won = 1 THEN 1 ELSE 0 END AS aw,
                   CASE WHEN against = 1 AND won = 0 THEN 1 ELSE 0 END AS al,
                   ts,
                   won IS NULL AS undecided
            FROM (
                SELECT p.primary_id AS pid,
                       p.name AS name,
                       CASE WHEN MIN(me.team) IN (0, 1) AND MIN(p.team) IN (0, 1)
                            THEN MIN(p.team) != MIN(me.team)
                            ELSE MAX(COALESCE(p.is_opponent, 0)) != MIN(COALESCE(me.is_opponent, 0)) END AS against,
                       CASE WHEN COALESCE(m.result_pending, 0) != 0 THEN NULL
                            WHEN MIN(COALESCE(me.is_opponent, 0)) = 0 THEN m.win ELSE 1 - m.win END AS won,
                       CAST(strftime('%s', m.timestamp) AS INTEGER) AS ts
                FROM MatchPlayers p
                JOIN MatchPlayers me ON me.match_id = p.match_id AND me.primary_id = ?1
                JOIN Matches m ON m.id = p.match_id
                WHERE p.primary_id != ?1
                  AND p.primary_id NOT LIKE 'Unknown|%'
    )";
        if (onlyPlayer.empty()) sql += " AND COALESCE(m.result_pending, 0) = 0 AND m.win IS NOT NULL";
        if (!onlyPlayer.empty()) sql += " AND p.primary_id = ?2";
        if (excludeMatchId > 0) sql += " AND m.id != ?3";
        sql += R"(
                GROUP BY m.id, p.primary_id
            )
    )";
        sql += R"(
            UNION ALL
            SELECT primary_id, name, wins_with, losses_with, wins_against, losses_against, last_seen, 0
            FROM ImportedEncounters
            WHERE account = ?1 AND primary_id != ?1
    )";
        if (!onlyPlayer.empty()) sql += " AND primary_id = ?2";
        sql += R"(
        )
        GROUP BY pid
        ORDER BY SUM(ww + wl + aw + al) DESC, 7 DESC
        LIMIT 500;
    )";

        try {
            sqlite::Statement stmt(db, sql);
            stmt.Bind(1, account);
            if (!onlyPlayer.empty()) stmt.Bind(2, onlyPlayer);
            if (excludeMatchId > 0) stmt.Bind(3, excludeMatchId);

            std::vector<PersonRecord> people;
            while (stmt.Step()) {
                PersonRecord person;
                person.primaryId = stmt.Get<std::string>(0);
                person.name = stmt.Get<std::string>(1);
                person.winsWith = stmt.Get<int>(2);
                person.lossesWith = stmt.Get<int>(3);
                person.winsAgainst = stmt.Get<int>(4);
                person.lossesAgainst = stmt.Get<int>(5);
                person.lastSeenUnix = stmt.Get<int64_t>(6);
                person.undecidedGames = stmt.Get<int>(7);
                people.push_back(std::move(person));
            }
            return people;
        } catch (const std::exception& e) {
            std::cerr << "[Database] Encounter query failed: " << e.what() << "\n";
            return std::nullopt;
        }
    }

    std::optional<PersonRecord> HistoryRepository::GetPlayerEncounterRecord(sqlite::Connection& db, const std::string& account, const std::string& primaryId) {
        if (primaryId.empty()) return std::nullopt;
        auto records = QueryEncounterRecords(db, account, primaryId);
        if (!records) return std::nullopt;
        if (!records->empty()) return std::move(records->front());
        PersonRecord none;
        none.primaryId = primaryId;
        return none;
    }

    void HistoryRepository::GetPeopleRecords(sqlite::Connection& db, const std::string& primaryId, std::vector<PersonRecord>& outPeople) {
        outPeople.clear();
        if (auto records = QueryEncounterRecords(db, primaryId)) {
            outPeople = std::move(*records);
        }
    }

    void HistoryRepository::GetMatchOutcomes(sqlite::Connection& db, const std::string& primaryId, std::vector<MatchOutcome>& outMatches) {
        outMatches.clear();
        if (!db.IsOpen() || primaryId.empty()) return;

        const char* sql = R"(
        SELECT strftime('%s', Matches.timestamp),
               CAST(strftime('%H', Matches.timestamp, 'localtime') AS INTEGER),
               Matches.win <> COALESCE(MatchPlayers.is_opponent, 0), Matches.gamemode, Matches.player_count, Matches.playlist_id
        FROM Matches
        JOIN MatchPlayers ON MatchPlayers.match_id = Matches.id AND MatchPlayers.primary_id = ?
        WHERE COALESCE(Matches.result_pending, 0) = 0
        ORDER BY Matches.timestamp ASC, Matches.id ASC;
    )";

        sqlite::Statement stmt(db, sql);
        stmt.Bind(1, primaryId);
        while (stmt.Step()) {
            MatchOutcome outcome;
            outcome.endedAtUnix = stmt.Get<int64_t>(0);
            outcome.localHour = stmt.Get<int>(1);
            outcome.win = stmt.Get<int>(2) != 0;
            bool ranked = false;
            outcome.playlist = DescribeMatchPlaylist(stmt, 3, 4, 5, ranked);
            outMatches.push_back(std::move(outcome));
        }
    }

    namespace {
        constexpr const char* kAnalysisFilter = R"(
            AND m.win IS NOT NULL
            AND CAST(strftime('%s', m.timestamp) AS INTEGER) >= ?2
            AND CAST(strftime('%s', m.timestamp) AS INTEGER) < ?3
            AND (?4 < 0 OR m.playlist_id = ?4)
        )";

        void BindWindow(sqlite::Statement& stmt, const AnalyticsWindow& window) {
            stmt.Bind(2, window.startUnix);
            stmt.Bind(3, window.endExclusive);
            stmt.Bind(4, window.playlistId);
        }
    }

    void HistoryRepository::GetMatchMmrContext(sqlite::Connection& db, const std::string& primaryId,
                                               std::vector<MatchMmrContext>& out, const AnalyticsWindow* window) {
        out.clear();
        if (!db.IsOpen() || primaryId.empty()) return;

        static const auto makeQuery = [](bool analysis) {
            std::string sql = R"(
                SELECT m.id, m.playlist_id, m.gamemode, m.player_count, m.win <> COALESCE(me.is_opponent, 0),
                       CAST(round(unixepoch(m.timestamp, 'subsec') * 1000) AS INTEGER), m.rating_generation,
                       p.primary_id = ?1, p.mmr, p.mmr_estimated, NOT )";
            sql += kSameSide;
            sql += ", ";
            sql += analysis ? kJoinedRatingColumns : "r.rating_key, r.pre_state, r.pre_mmr, r.pre_evidence_json";
            sql += R"(
                FROM Matches m
                JOIN MatchPlayers p ON p.match_id = m.id
                LEFT JOIN MatchRatingAttributions r ON r.player_row_id = p.id AND m.rating_generation IS NOT NULL
                JOIN MatchPlayers me ON me.id=(SELECT MIN(id) FROM MatchPlayers WHERE match_id=m.id AND primary_id=?1)
                WHERE COALESCE(m.result_pending,0)=0
                  AND p.id=(SELECT MIN(id) FROM MatchPlayers WHERE match_id=m.id AND primary_id=p.primary_id)
            )";
            if (analysis) sql += kAnalysisFilter;
            sql += " ORDER BY m.timestamp, m.id, p.id;";
            return sql;
        };
        static const auto historySql = makeQuery(false);
        static const auto analysisSql = makeQuery(true);
        sqlite::Statement stmt(db, window ? analysisSql : historySql);
        stmt.Bind(1, primaryId);
        if (window) BindWindow(stmt, *window);
        std::optional<int64_t> matchId;
        std::string_view key;
        bool native = false;
        MatchMmrContext ctx;
        const auto finish = [&] {
            if (!matchId) return;
            if (ctx.teamCount > 0) ctx.teamAvg /= ctx.teamCount;
            if (ctx.oppCount > 0) ctx.oppAvg /= ctx.oppCount;
            out.push_back(std::move(ctx));
        };
        while (stmt.Step()) {
            const auto id = stmt.Get<int64_t>(0);
            const auto endedMs = stmt.Get<int64_t>(5);
            if (matchId != id) {
                finish();
                matchId = id;
                ctx = {};
                ctx.matchId = id;
                bool ranked = false;
                std::string playlist = DescribeMatchPlaylist(stmt, 2, 3, 1, ranked);
                ctx.playlist = ranked ? std::move(playlist) : "Casual";
                ctx.win = stmt.Get<int>(4) != 0;
                ctx.endedAtUnix = endedMs / 1000;
                native = !stmt.IsNull(6);
                const auto* playlistMetadata = stmt.IsNull(1) ? nullptr : PlaylistMetadata::Find(stmt.Get<int>(1));
                key = playlistMetadata ? std::string_view(playlistMetadata->mmrKey) : std::string_view{};
            }
            int mmr = 0;
            if (!native) {
                if (window && stmt.Get<bool>(9) && !stmt.Get<bool>(7)) continue;
                mmr = stmt.Get<int>(8);
            } else if (!key.empty() && stmt.Get<std::string>(11) == key) {
                if (window && stmt.Get<bool>(7)) {
                    // Gap trends use the roster lookup; Pro tracks observed account boundaries instead.
                    const auto row = MatchRatingAttributions::ReadJoined(stmt, 11);
                    if (!row) continue;
                    if (row->post.state == RatingSideState::Observed)
                        mmr = *row->post.mmr;
                    else if (row->pre.state == RatingSideState::Observed)
                        mmr = *row->pre.mmr;
                    if (const auto delta = MatchRatingDelta(*row); delta && !delta->estimated) ctx.measuredChange = delta->value;
                } else {
                    const auto pre = MatchRatingAttributions::ReadPre(stmt, window ? 17 : 12);
                    if (pre && pre->evidence) {
                        const auto& evidence = *pre->evidence;
                        if (evidence.rosterReceivedAtMs) {
                            if (*evidence.rosterReceivedAtMs <= endedMs) mmr = *evidence.rosterMmr;
                        } else if (pre->state == RatingSideState::Estimated && evidence.receivedAtMs <= endedMs) {
                            mmr = *pre->mmr;
                        }
                    }
                }
            }
            if (stmt.Get<bool>(7)) {
                ctx.myMmr = mmr;
                ctx.mmrEstimated = !native && stmt.Get<bool>(9);
            }
            if (mmr <= 0 || stmt.IsNull(10)) continue;
            if (stmt.Get<bool>(10)) {
                ctx.oppAvg += mmr;
                ++ctx.oppCount;
            } else {
                ctx.teamAvg += mmr;
                ++ctx.teamCount;
            }
        }
        finish();
    }

    namespace {
        std::map<std::string, GamemodeStat> QueryGamemodeStats(sqlite::Connection& db, const std::string& primaryId,
                                                               std::optional<std::string_view> gamemode = std::nullopt) {
            if (primaryId.empty()) return {};
            std::map<std::string, GamemodeStat> stats;

            std::string sql = R"(
                SELECT Matches.gamemode,
                       SUM(Matches.win <> COALESCE(MatchPlayers.is_opponent, 0)),
                       SUM(Matches.win = COALESCE(MatchPlayers.is_opponent, 0)),
                       COUNT(*)
                FROM MatchPlayers
                JOIN Matches ON MatchPlayers.match_id = Matches.id
                WHERE MatchPlayers.primary_id = ?1
                  AND COALESCE(Matches.result_pending, 0) = 0
                  AND Matches.gamemode IS NOT NULL
            )";
            if (gamemode) sql += " AND Matches.gamemode = ?2";
            sql += " GROUP BY Matches.gamemode;";

            sqlite::Statement stmt(db, sql);
            stmt.Bind(1, primaryId);
            if (gamemode) stmt.Bind(2, *gamemode);
            while (stmt.Step()) {
                stats.emplace(stmt.Get<std::string>(0), GamemodeStat{
                                                            .wins = stmt.Get<int>(1),
                                                            .losses = stmt.Get<int>(2),
                                                            .total = stmt.Get<int>(3)});
            }
            return stats;
        }
    }

    void HistoryRepository::GetGamemodeStats(sqlite::Connection& db, const std::string& primaryId, const std::string& gamemode, int& wins, int& losses, int& gamesPlayed) {
        const auto stats = QueryGamemodeStats(db, primaryId, gamemode);
        GamemodeStat result;
        if (!stats.empty()) result = stats.begin()->second;
        wins = result.wins;
        losses = result.losses;
        gamesPlayed = result.total;
    }

    AccountStats HistoryRepository::LoadAccountStats(sqlite::Connection& db, const std::string& primaryId) {
        AccountStats stats;
        GetStreakStats(db, primaryId, stats.currentWins, stats.currentLosses, stats.longestWins, stats.longestLosses);
        stats.gamemodes = QueryGamemodeStats(db, primaryId);
        return stats;
    }

    void HistoryRepository::GetStreakStats(sqlite::Connection& db, const std::string& primaryId, int& outCurWin, int& outCurLoss, int& outLongestWin, int& outLongestLoss) {
        outCurWin = 0;
        outCurLoss = 0;
        outLongestWin = 0;
        outLongestLoss = 0;
        if (primaryId.empty()) return;

        const char* sql = R"(
        SELECT Matches.win <> COALESCE(MatchPlayers.is_opponent, 0) FROM Matches
        JOIN MatchPlayers ON MatchPlayers.match_id = Matches.id
        WHERE MatchPlayers.primary_id = ?1 AND COALESCE(Matches.result_pending, 0) = 0
        ORDER BY Matches.timestamp DESC, Matches.id DESC;
    )";

        sqlite::Statement stmt(db, sql);
        stmt.Bind(1, primaryId);

        int previous = -1;
        int runLength = 0;
        bool initialRun = true;
        while (stmt.Step()) {
            const int win = stmt.Get<int>(0);
            if (win != previous) {
                if (previous != -1) initialRun = false;
                previous = win;
                runLength = 0;
            }
            ++runLength;
            if (win == 1) {
                if (initialRun) outCurWin = runLength;
                outLongestWin = (std::max)(outLongestWin, runLength);
            } else {
                if (initialRun) outCurLoss = runLength;
                outLongestLoss = (std::max)(outLongestLoss, runLength);
            }
        }
    }

    std::vector<PlayerStatRow> HistoryRepository::GetPlayerStatSeries(sqlite::Connection& db, const std::string& primaryId,
                                                                      const std::string& playlistFilter,
                                                                      int limit) {
        std::vector<PlayerStatRow> rows;
        if (!db.IsOpen() || primaryId.empty()) return rows;

        if (limit <= 0) limit = 100;
        const std::string normalizedFilter = NormalizeStatSeriesPlaylistFilter(playlistFilter);
        const bool filtered = !normalizedFilter.empty();

        std::string sql = std::string(R"(
        SELECT m.id, m.match_guid, strftime('%s', m.timestamp),
               m.gamemode, COALESCE(m.playlist_id, -1),
        )") + kPlayerScoreline +
                          R"(,
               MatchPlayerStats.score, COALESCE(MatchPlayerStats.goals, 0),
               COALESCE(MatchPlayerStats.assists, 0), COALESCE(MatchPlayerStats.saves, 0),
               COALESCE(MatchPlayerStats.shots, 0), COALESCE(MatchPlayerStats.demos, 0),
               MatchPlayerStats.touches, MatchPlayerStats.car_touches,
               MatchPlayerStats.max_goal_speed, MatchPlayerStats.fastest_goal_time,
               CASE WHEN )" +
                          kRecorder + R"( THEN MatchLocalStats.match_id END, COALESCE(MatchLocalStats.boost_collected, 0),
               COALESCE(MatchLocalStats.demoed, 0), COALESCE(MatchLocalStats.crossbars, 0),
               MatchLocalStats.hardest_crossbar, MatchLocalStats.max_ball_speed,
               COALESCE(MatchLocalStats.own_goals, 0), MatchLocalStats.duration_seconds,
               MatchLocalStats.overtime_seconds, COALESCE(MatchLocalStats.stats_version, 1)
        FROM MatchPlayerStats
        JOIN Matches m ON m.id = MatchPlayerStats.match_id
        JOIN MatchPlayers me ON me.id = (SELECT MIN(id) FROM MatchPlayers WHERE match_id = m.id AND primary_id = ?1)
        LEFT JOIN MatchLocalStats ON MatchLocalStats.match_id = m.id
        WHERE MatchPlayerStats.primary_id = ?1 AND COALESCE(m.result_pending, 0) = 0
    )";
        if (filtered) sql += " AND m.gamemode = ?2";
        sql += filtered ? " ORDER BY m.timestamp DESC, m.id DESC LIMIT ?3;"
                        : " ORDER BY m.timestamp DESC, m.id DESC LIMIT ?2;";

        try {
            sqlite::Statement stmt(db, sql);
            stmt.Bind(1, primaryId);
            if (filtered) {
                stmt.Bind(2, normalizedFilter);
                stmt.Bind(3, limit);
            } else {
                stmt.Bind(2, limit);
            }

            while (stmt.Step()) {
                PlayerStatRow row;
                row.matchId = stmt.Get<int64_t>(0);
                row.matchGuid = stmt.Get<std::string>(1);
                row.timestampUnix = stmt.Get<int64_t>(2);
                row.playlist = stmt.Get<std::string>(3);
                row.playlistId = stmt.Get<int>(4);
                row.ourScore = stmt.Get<int>(5);
                row.theirScore = stmt.Get<int>(6);
                row.win = stmt.Get<int>(7) != 0;
                row.score = stmt.Get<std::optional<int>>(8);
                row.goals = stmt.Get<int>(9);
                row.assists = stmt.Get<int>(10);
                row.saves = stmt.Get<int>(11);
                row.shots = stmt.Get<int>(12);
                row.demos = stmt.Get<int>(13);
                row.touches = stmt.Get<std::optional<int>>(14);
                row.carTouches = stmt.Get<std::optional<int>>(15);
                row.maxGoalSpeed = stmt.Get<std::optional<float>>(16);
                row.fastestGoalTime = stmt.Get<std::optional<float>>(17);

                row.hasLocalStats = !stmt.IsNull(18);
                if (row.hasLocalStats) {
                    row.boostCollected = stmt.Get<int>(19);
                    row.demoed = stmt.Get<int>(20);
                    row.crossbars = stmt.Get<int>(21);
                    row.hardestCrossbar = stmt.Get<std::optional<float>>(22);
                    row.maxBallSpeed = stmt.Get<std::optional<float>>(23);
                    row.ownGoals = stmt.Get<int>(24);
                }
                row.durationSeconds = stmt.Get<std::optional<float>>(25);
                row.overtimeSeconds = stmt.Get<std::optional<float>>(26);
                row.statsVersion = stmt.Get<int>(27);

                rows.push_back(std::move(row));
            }
        } catch (const std::exception& e) {
            std::cerr << "[Database] GetPlayerStatSeries failed: " << e.what() << "\n";
        }
        return rows;
    }

    DetailedStatsSummary HistoryRepository::GetDetailedStatsSummary(sqlite::Connection& db) {
        const char* sql = R"(
        SELECT COUNT(*), COALESCE(MIN(substr(Matches.timestamp, 1, 10)), '')
        FROM Matches
        WHERE EXISTS (SELECT 1 FROM MatchLocalStats s WHERE s.match_id = Matches.id)
           OR EXISTS (SELECT 1 FROM MatchPlayerStats p WHERE p.match_id = Matches.id);
    )";

        DetailedStatsSummary summary;
        sqlite::Statement stmt(db, sql);
        if (stmt.Step()) {
            summary.matchCount = stmt.Get<int>(0);
            if (summary.matchCount > 0) summary.sinceDate = stmt.Get<std::string>(1);
        }
        return summary;
    }

    namespace {
        // Older unlinked saves have no owner column. MatchRepository writes the local player first.
        constexpr auto kRecapAccount = R"(
            WHERE me.primary_id = ?1 AND COALESCE(me.is_opponent, 0) = 0
              AND (m.session_id IS NULL OR s.account = ?1)
              AND (m.rating_owner IS NULL OR m.rating_owner = ?1)
              AND me.id = (SELECT MIN(id) FROM MatchPlayers WHERE match_id = m.id
                           AND (primary_id = ?1 OR (m.session_id IS NULL AND m.rating_owner IS NULL)))
        )";

        std::string RecapRatingKey(int playlistId, const std::string& mode) {
            if (PlaylistMetadata::HasAuthoritativeId(playlistId)) return PlaylistMetadata::MmrKey(playlistId);
            return PlaylistMetadata::FindRatingMode(mode) && mode != "best" ? mode : std::string{};
        }

        using LegacyTracks = std::unordered_map<std::string, std::vector<LegacyGameRow>>;

        // Only legacy games need history outside the recap. Keep a separate predecessor per rating
        // bucket, even when old saves have blank gamemodes or multiple IDs share one casual rating.
        void ReadRecapLegacyRatings(sqlite::Connection& db, std::string_view account, LegacyTracks& tracks,
                                    const std::unordered_map<int64_t, size_t>& selected, std::vector<MatchRow>& rows) {
            static const std::string sql = std::string(R"(
                SELECT m.id, m.playlist_id, m.gamemode, m.result_pending, m.win, me.mmr, me.mmr_estimated
                FROM MatchPlayers me JOIN Matches m ON m.id = me.match_id
                LEFT JOIN Sessions s ON s.id = m.session_id
            )") + kRecapAccount + R"(
                  AND m.rating_generation IS NULL AND (m.result_pending = 1 OR m.win IN (0, 1))
                ORDER BY m.timestamp, m.id;
            )";
            sqlite::Statement stmt(db, sql);
            stmt.Bind(1, account);
            while (stmt.Step()) {
                const auto key = RecapRatingKey(stmt.IsNull(1) ? -1 : stmt.Get<int>(1), stmt.Get<std::string>(2));
                if (auto it = tracks.find(key); it != tracks.end())
                    it->second.push_back({stmt.Get<int64_t>(0), stmt.Get<bool>(3), stmt.Get<bool>(4), stmt.Get<int>(5), stmt.Get<bool>(6)});
            }
            for (const auto& [key, games] : tracks) {
                size_t firstPending = 0;
                const LegacyGameRow* previous = nullptr;
                for (size_t i = 0; i < games.size(); ++i) {
                    const auto& game = games[i];
                    if (game.pending) continue;
                    if (const auto it = selected.find(game.id); it != selected.end()) {
                        auto& row = rows[it->second];
                        SetLegacyRating(row, previous ? previous->mmr : 0, game.mmr, previous && previous->estimated, game.estimated);
                        if (firstPending < i) {
                            LegacyEstimates estimates;
                            EstimateLegacyRun(games, firstPending, i, estimates);
                            ApplyLegacyEstimate(row, estimates, game.id);
                        }
                    }
                    previous = &game;
                    firstPending = i + 1;
                }
            }
        }
    }

    std::vector<MatchRow> HistoryRepository::GetRecapMatches(sqlite::Connection& db, const RecapMatchesKey& key) {
        const bool archived = key.sessionId > 0;
        const auto sql = std::string(R"(
            SELECT m.id, m.match_guid, unixepoch(m.timestamp), m.arena, m.win, m.our_score, m.their_score,
                   NULLIF(m.playlist_id, -1), m.gamemode, m.player_count, me.name, mate.name,
                   ps.score, ps.goals, ps.assists, ps.saves, ps.shots, m.rating_generation,
        )") + kJoinedRatingColumns +
                         R"(
            FROM Matches m CROSS JOIN MatchPlayers me ON me.match_id = m.id
            LEFT JOIN Sessions s ON s.id = m.session_id
            LEFT JOIN MatchPlayerStats ps ON ps.match_id = m.id AND ps.primary_id = ?1
            LEFT JOIN MatchPlayers mate ON mate.match_id = m.id AND mate.primary_id IS NOT ?1
              AND mate.name <> '' AND COALESCE(mate.is_opponent, 0) = 0
              AND (me.team IS NULL OR mate.team IS NULL OR mate.team = me.team)
        )" + kRatingJoin +
                         kRecapAccount + R"(
              AND COALESCE(m.result_pending, 0) = 0 AND m.win IN (0, 1)
        )" + (archived ? " AND m.session_id = ?2" : " AND m.match_guid IN (SELECT value FROM json_each(?2) WHERE value <> '')") +
                         " ORDER BY m.timestamp, m.id, mate.id;";
        sqlite::Statement stmt(db, sql);
        stmt.Bind(1, key.account);
        if (archived)
            stmt.Bind(2, key.sessionId);
        else
            stmt.Bind(2, nlohmann::json(key.matchGuids).dump());

        std::vector<MatchRow> rows;
        LegacyTracks tracks;
        std::unordered_map<int64_t, size_t> legacy;
        while (stmt.Step()) {
            const auto matchId = stmt.Get<int64_t>(0);
            if (rows.empty() || rows.back().matchId != matchId) {
                auto& row = rows.emplace_back();
                row.matchId = matchId;
                row.matchGuid = stmt.Get<std::string>(1);
                row.timestampUnix = stmt.Get<int64_t>(2);
                row.arena = stmt.Get<std::string>(3);
                row.win = stmt.Get<bool>(4);
                row.ourScore = stmt.Get<int>(5);
                row.theirScore = stmt.Get<int>(6);
                row.hasScore = !stmt.IsNull(5) && !stmt.IsNull(6) && row.ourScore >= 0 && row.theirScore >= 0;
                row.playlistId = stmt.IsNull(7) ? -1 : stmt.Get<int>(7);
                row.playlist = DescribeMatchPlaylist(stmt, 8, 9, 7, row.ranked);
                const auto* playlist = PlaylistMetadata::Find(row.playlistId);
                row.gamemode = playlist ? playlist->storageMode : stmt.Get<std::string>(8);
                if (row.gamemode == "casual" && !playlist) row.playlist = "Casual";
                row.localPlayerName = stmt.Get<std::string>(10);
                row.myScore = stmt.Get<std::optional<int>>(12);
                row.myGoals = stmt.Get<std::optional<int>>(13);
                row.myAssists = stmt.Get<std::optional<int>>(14);
                row.mySaves = stmt.Get<std::optional<int>>(15);
                row.myShots = stmt.Get<std::optional<int>>(16);

                auto bucket = RecapRatingKey(row.playlistId, row.gamemode);
                if (!bucket.empty()) {
                    if (stmt.IsNull(17)) {
                        tracks.try_emplace(std::move(bucket));
                        legacy.emplace(matchId, rows.size() - 1);
                    } else if (const auto rating = MatchRatingAttributions::ReadJoined(stmt, 18); rating && rating->ratingKey == bucket) {
                        SetNativeRating(row, *rating);
                    }
                }
            }
            if (!stmt.IsNull(11)) rows.back().teammates.push_back(stmt.Get<std::string>(11));
        }
        if (!legacy.empty()) ReadRecapLegacyRatings(db, key.account, tracks, legacy, rows);
        return rows;
    }

    void HistoryRepository::QueryMatches(sqlite::Connection& db, const MatchQuery& query, std::vector<MatchRow>& outRows, int& outTotalCount) {
        outRows.clear();
        outTotalCount = 0;
        if (query.account.empty()) return;

        std::vector<BoundSqlParam> params;
        auto addParam = [&](auto value) -> int {
            params.emplace_back(std::move(value));
            return static_cast<int>(params.size());
        };

        (void)addParam(query.account); // ?1

        std::string whereSql;
        if (query.lineupPlaylistId >= 0) {
            whereSql += " AND m.playlist_id = ?" + std::to_string(addParam(query.lineupPlaylistId));
        } else if (query.playlistLabel.has_value() && !query.playlistLabel->empty()) {
            const std::string lower = ToLowerAscii(*query.playlistLabel);
            if (lower != "all") {
                if (lower == "extra" || lower == "extras") {
                    whereSql += " AND m.gamemode IN ('hoops', 'rumble', 'dropshot', 'snowday', 'heatseeker')";
                } else if (lower == "ranked") {
                    whereSql += " AND COALESCE(m.gamemode, '') != 'casual'";
                } else if (lower == "casual") {
                    whereSql += " AND m.gamemode = 'casual'";
                } else {
                    std::string mapped = *query.playlistLabel;
                    if (lower == "1v1" || lower == "duel")
                        mapped = "1v1";
                    else if (lower == "2v2" || lower == "doubles")
                        mapped = "2v2";
                    else if (lower == "3v3" || lower == "standard")
                        mapped = "3v3";
                    else if (lower == "hoops")
                        mapped = "hoops";
                    else if (lower == "rumble")
                        mapped = "rumble";
                    else if (lower == "dropshot")
                        mapped = "dropshot";
                    else if (lower == "snow day" || lower == "snowday" || lower == "snow_day")
                        mapped = "snowday";
                    else if (lower == "heatseeker")
                        mapped = "heatseeker";
                    else if (lower == "tournament" || lower == "tournament match" || lower == "t" || lower == "tourny")
                        mapped = "t";
                    const int pMode = addParam(std::move(mapped));
                    whereSql += " AND m.gamemode = ?" + std::to_string(pMode);
                }
            }
        }

        if (query.ranked.has_value()) {
            if (*query.ranked) {
                whereSql += " AND COALESCE(m.gamemode, '') != 'casual'";
            } else {
                whereSql += " AND m.gamemode = 'casual'";
            }
        }

        if (query.win.has_value()) {
            const int pWin = addParam(*query.win ? 1 : 0);
            whereSql += " AND (m.win <> COALESCE(me.is_opponent, 0)) = ?" + std::to_string(pWin);
        }

        if (query.fromUnix > 0) {
            const int pFrom = addParam(query.fromUnix);
            whereSql += " AND CAST(strftime('%s', m.timestamp) AS INTEGER) >= ?" + std::to_string(pFrom);
        }

        if (query.toUnix > 0) {
            const int pTo = addParam(query.toUnix);
            whereSql += " AND CAST(strftime('%s', m.timestamp) AS INTEGER) <= ?" + std::to_string(pTo);
        }

        if (!query.arena.empty() && ToLowerAscii(query.arena) != "all") {
            const int pExact = addParam(query.arena);
            const int pLike = addParam(EscapeLikePattern(query.arena));
            whereSql += " AND (LOWER(m.arena) = LOWER(?" + std::to_string(pExact) +
                        ") OR m.arena LIKE ?" + std::to_string(pLike) + " ESCAPE '\\')";
        }

        if (!query.teammateIds.empty()) {
            whereSql += " AND m.win IS NOT NULL";
            for (const auto& id : query.teammateIds) {
                whereSql += " AND EXISTS (SELECT 1 FROM MatchPlayers p WHERE p.match_id=m.id AND p.primary_id=?" +
                            std::to_string(addParam(id)) + " AND " + kSameSide + ")";
            }
        }

        const auto filterPlayer = [&](const std::string& player, bool against) {
            if (player.empty()) return;
            const int pId = addParam(player);
            const int pLike = addParam(EscapeLikePattern(player));
            whereSql += " AND EXISTS (SELECT 1 FROM MatchPlayers p WHERE p.match_id = m.id AND p.primary_id != ?1 AND ";
            if (against) whereSql += "NOT ";
            whereSql += kSameSide;
            whereSql += " AND (p.primary_id = ?" + std::to_string(pId) +
                        " OR p.name LIKE ?" + std::to_string(pLike) + " ESCAPE '\\'))";
        };
        filterPlayer(query.withPlayer, false);
        filterPlayer(query.againstPlayer, true);

        if (!query.nameSearch.empty()) {
            const int pLike = addParam(EscapeLikePattern(query.nameSearch));
            whereSql += " AND EXISTS (SELECT 1 FROM MatchPlayers np WHERE np.match_id = m.id"
                        " AND np.name LIKE ?" +
                        std::to_string(pLike) + " ESCAPE '\\')";
        }

        std::string orderSql;
        switch (query.sort) {
        case MatchQuery::Sort::Oldest:
            orderSql = "ORDER BY p.timestamp ASC, p.id ASC";
            break;
        case MatchQuery::Sort::BiggestWin:
            orderSql = "ORDER BY p.mmr_delta DESC NULLS LAST, p.timestamp DESC, p.id DESC";
            break;
        case MatchQuery::Sort::BiggestLoss:
            orderSql = "ORDER BY p.mmr_delta ASC NULLS LAST, p.timestamp DESC, p.id DESC";
            break;
        case MatchQuery::Sort::ScoreMargin:
            orderSql = "ORDER BY (p.our_score - p.their_score) DESC, ABS(p.our_score - p.their_score) DESC, p.timestamp DESC, p.id DESC";
            break;
        case MatchQuery::Sort::Newest:
        default:
            orderSql = "ORDER BY p.timestamp DESC, p.id DESC";
            break;
        }

        const std::vector<BoundSqlParam> filterParams = params;
        const int limit = query.limit > 0 ? query.limit : 100;
        const int offset = (std::max)(0, query.offset);
        const int pLimit = addParam(limit);
        const int pOffset = addParam(offset);

        const bool sortByDelta = query.sort == MatchQuery::Sort::BiggestWin || query.sort == MatchQuery::Sort::BiggestLoss;
        const bool chronological = query.sort == MatchQuery::Sort::Newest || query.sort == MatchQuery::Sort::Oldest;
        const auto estimates = EstimateLegacyRuns(db, query.account);
        std::string sql = std::string("WITH AccountMatches AS ("
                                      "    SELECT m.id, m.timestamp, m.arena, ") +
                          kPlayerScoreline + ","
                                             "           m.match_guid, m.playlist_id, m.gamemode, m.player_count,"
                                             "           COALESCE(me.team, 0) AS my_team, me.id AS player_row_id, COUNT(*) OVER () AS total_count";
        if (sortByDelta) {
            sql += std::string(", match_rating_delta(r.rating_key, r.segment, r.ordinal, r.coverage,"
                               "r.pre_state, r.pre_mmr, r.pre_evidence_json, r.post_state, r.post_mmr, r.post_evidence_json,") +
                   "COALESCE((SELECT previous_mmr FROM LegacyEstimates WHERE id = me.id)," + kPreviousLegacyMmr + "), me.mmr) AS mmr_delta";
        }
        sql += " FROM MatchPlayers me JOIN Matches m ON m.id = me.match_id ";
        if (sortByDelta) sql += kRatingJoin;
        // Results are stored from the recording account's side, so only that side may be asked to settle one.
        const std::string pendingSql = query.pending ? " AND COALESCE(m.result_pending, 0) = 1 AND COALESCE(me.is_opponent, 0) = 0"
                                                     : " AND COALESCE(m.result_pending, 0) = 0";
        sql += " WHERE me.primary_id = ?1" + pendingSql + whereSql +
               "), " + LegacyRatings("?1");
        if (sortByDelta) sql += ", " + LegacyEstimateValues(estimates);
        if (chronological) {
            sql += R"(, RatingUpgrade AS (
                SELECT m.timestamp, m.id FROM MatchPlayers me JOIN Matches m ON m.id = me.match_id
                WHERE me.primary_id = ?1 AND COALESCE(m.result_pending, 0) = 0 AND m.rating_generation IS NOT NULL
                ORDER BY m.timestamp, m.id LIMIT 1
            ))";
        }
        sql += ", Paged AS (SELECT * FROM AccountMatches p " + orderSql +
               " LIMIT ?" + std::to_string(pLimit) + " OFFSET ?" + std::to_string(pOffset) + ") ";
        sql += "SELECT p.id, CAST(strftime('%s', p.timestamp) AS INTEGER), p.arena,"
               "       p.our_score, p.their_score, p.win, p.match_guid, p.playlist_id,"
               "       p.gamemode, p.player_count, p.total_count, p.my_team, "
               "       COALESCE(ru.ballchasing_url, ''), mps.score, mps.goals, mps.assists, mps.saves, mps.shots,"
               "       (CASE WHEN p.win = 1 AND mps.score > 0 AND mps.score = (SELECT MAX(score) FROM MatchPlayerStats WHERE match_id = p.id) THEN 1 ELSE 0 END),"
               "       (COALESCE(mls.overtime_seconds, 0) > 0), ma.data, ";
        sql += std::string("me.mmr, ") + kPreviousLegacyMmr + ", " + kJoinedRatingColumns + ", ";
        sql += chronological ? "(p.timestamp < upgrade.timestamp OR (p.timestamp = upgrade.timestamp AND p.id < upgrade.id)), " : "0, ";
        sql += "p.player_row_id ";
        sql += std::string("FROM Paged p JOIN Matches m ON m.id = p.id JOIN MatchPlayers me ON me.id = p.player_row_id ") + kRatingJoin;
        if (chronological) sql += "LEFT JOIN RatingUpgrade upgrade ON 1 ";
        sql += "LEFT JOIN (SELECT match_guid, ballchasing_url FROM ReplayUploads WHERE match_guid IS NOT NULL AND match_guid != '' AND ballchasing_url IS NOT NULL AND ballchasing_url != '' GROUP BY match_guid) ru ON ru.match_guid = p.match_guid "
               "LEFT JOIN MatchPlayerStats mps ON mps.match_id = p.id AND mps.primary_id = ?1 "
               "LEFT JOIN MatchLocalStats mls ON mls.match_id = p.id "
               "LEFT JOIN MatchAnalytics ma ON ma.match_id = p.id ";
        sql += orderSql;
        sql += ";";

        {
            sqlite::Statement stmt(db, sql);
            BindParams(stmt, params);

            std::vector<int64_t> pageMatchIds;
            while (stmt.Step()) {
                MatchRow row;
                row.matchId = stmt.Get<int64_t>(0);
                row.timestampUnix = stmt.Get<int64_t>(1);
                row.arena = stmt.Get<std::string>(2);
                row.hasScore = !stmt.IsNull(3) && !stmt.IsNull(4);
                row.ourScore = stmt.Get<int>(3);
                row.theirScore = stmt.Get<int>(4);
                row.win = stmt.Get<int>(5) != 0;
                row.pending = query.pending;
                row.matchGuid = stmt.Get<std::string>(6);
                row.playlistId = stmt.IsNull(7) ? -1 : stmt.Get<int>(7);
                row.gamemode = stmt.Get<std::string>(8);
                row.playlist = DescribeMatchPlaylist(stmt, 8, 9, 7, row.ranked);
                if (outTotalCount == 0) outTotalCount = stmt.Get<int>(10);
                const int myTeam = stmt.Get<int>(11);
                row.ballchasingUrl = stmt.Get<std::string>(12);
                row.hasBallchasing = !row.ballchasingUrl.empty();
                SetMatchRating(row, stmt, 21, 22, 23);
                ApplyLegacyEstimate(row, estimates, stmt.Get<int64_t>(36));
                row.beforeRatingUpgrade = stmt.Get<bool>(35);
                if (!stmt.IsNull(13)) row.myScore = stmt.Get<int>(13);
                if (!stmt.IsNull(14)) row.myGoals = stmt.Get<int>(14);
                if (!stmt.IsNull(15)) row.myAssists = stmt.Get<int>(15);
                if (!stmt.IsNull(16)) row.mySaves = stmt.Get<int>(16);
                if (!stmt.IsNull(17)) row.myShots = stmt.Get<int>(17);
                row.mvp = stmt.Get<int>(18) != 0;
                row.overtime = stmt.Get<int>(19) != 0;

                if (!stmt.IsNull(20)) {
                    std::string analyticsData = stmt.Get<std::string>(20);
                    auto parsed = nlohmann::json::parse(analyticsData, nullptr, false);
                    if (!parsed.is_discarded()) {
                        if (auto analytics = MatchAnalyticsFromJson(parsed)) {
                            row.endedEarly = analytics->EndedEarly();
                            if (!row.pending) row.scoreline = AnalyzeScoreline(*analytics, myTeam, row.win);
                            if (!row.overtime && row.scoreline && row.scoreline->overtime) {
                                row.overtime = true;
                            }
                        }
                    }
                }

                pageMatchIds.push_back(row.matchId);
                outRows.push_back(std::move(row));
            }

            if (outRows.empty() && offset > 0) {
                const std::string countSql =
                    "SELECT COUNT(*) FROM ("
                    "    SELECT m.id FROM MatchPlayers me"
                    "    JOIN Matches m ON m.id = me.match_id"
                    "    WHERE me.primary_id = ?1" +
                    pendingSql + whereSql +
                    ");";
                sqlite::Statement countStmt(db, countSql);
                BindParams(countStmt, filterParams);
                if (countStmt.Step()) {
                    outTotalCount = countStmt.Get<int>(0);
                }
            }

            if (!pageMatchIds.empty()) {
                std::string inList;
                for (size_t i = 0; i < pageMatchIds.size(); ++i) {
                    if (i > 0) inList += ",";
                    inList += std::to_string(pageMatchIds[i]);
                }
                const std::string tmSql =
                    "SELECT p.match_id, p.name FROM MatchPlayers p "
                    "JOIN MatchPlayers me ON me.match_id = p.match_id AND me.primary_id = ?1 "
                    "WHERE p.match_id IN (" +
                    inList + ") AND p.primary_id != ?1 AND " + kSameSide + " ORDER BY p.match_id, p.id;";
                sqlite::Statement tmStmt(db, tmSql);
                tmStmt.Bind(1, query.account);
                std::unordered_map<int64_t, std::vector<std::string>> teammatesByMatch;
                while (tmStmt.Step()) {
                    std::string name = tmStmt.Get<std::string>(1);
                    if (!name.empty()) teammatesByMatch[tmStmt.Get<int64_t>(0)].push_back(std::move(name));
                }
                for (auto& row : outRows) {
                    if (auto it = teammatesByMatch.find(row.matchId); it != teammatesByMatch.end()) {
                        row.teammates = std::move(it->second);
                    }
                }
            }
        }
    }

    namespace {
        AnalyticsMatchRow ReadAnalyticsRow(const sqlite::Statement& stmt) {
            AnalyticsMatchRow row;
            row.matchId = stmt.Get<int64_t>(0);
            row.timestampUnix = stmt.Get<int64_t>(1);
            row.arena = stmt.Get<std::string>(2);
            row.ourScore = stmt.Get<int>(3);
            row.theirScore = stmt.Get<int>(4);
            row.win = stmt.Get<int>(5) != 0;
            row.playlistId = stmt.IsNull(6) ? -1 : stmt.Get<int>(6);
            row.playlist = DescribeMatchPlaylist(stmt, 7, 8, 6, row.ranked);
            row.myTeam = stmt.Get<int>(9);

            if (!stmt.IsNull(10)) {
                if (!stmt.IsNull(11)) row.score = stmt.Get<int>(11);
                if (!stmt.IsNull(12)) row.goals = stmt.Get<int>(12);
                if (!stmt.IsNull(13)) row.assists = stmt.Get<int>(13);
                if (!stmt.IsNull(14)) row.saves = stmt.Get<int>(14);
                if (!stmt.IsNull(15)) row.shots = stmt.Get<int>(15);
                if (!stmt.IsNull(16)) row.demos = stmt.Get<int>(16);
                if (!stmt.IsNull(17)) row.touches = stmt.Get<int>(17);
            }

            if (!stmt.IsNull(18)) {
                MatchLocalStatsRow lstats;
                lstats.boostCollected = stmt.Get<int>(19);
                lstats.demoed = stmt.Get<int>(20);
                lstats.crossbars = stmt.Get<int>(21);
                if (!stmt.IsNull(22)) {
                    lstats.hardestCrossbar = static_cast<float>(stmt.Get<double>(22));
                }
                if (!stmt.IsNull(23)) {
                    lstats.maxBallSpeed = static_cast<float>(stmt.Get<double>(23));
                }
                lstats.ownGoals = stmt.Get<int>(24);
                row.localStats = lstats;
            }
            row.durationSeconds = stmt.Get<std::optional<float>>(25);
            row.overtimeSeconds = stmt.Get<std::optional<float>>(26);

            if (!stmt.IsNull(27)) {
                std::string analyticsData = stmt.Get<std::string>(27);
                auto parsed = nlohmann::json::parse(analyticsData, nullptr, false);
                if (!parsed.is_discarded()) {
                    row.analytics = MatchAnalyticsFromJson(parsed);
                }
            }
            return row;
        }

        const auto kAnalyticsColumns = std::string(R"(
            SELECT m.id, CAST(strftime('%s', m.timestamp) AS INTEGER),
                   m.arena, )") + kPlayerScoreline +
                                       R"(,
                   m.playlist_id, m.gamemode, m.player_count,
                   COALESCE(me.team, -1),
                   mps.match_id, mps.score, mps.goals, mps.assists, mps.saves, mps.shots, mps.demos, mps.touches,
                   CASE WHEN )" + kRecorder +
                                       R"( THEN mls.match_id END,
                   mls.boost_collected, mls.demoed, mls.crossbars, mls.hardest_crossbar, mls.max_ball_speed, mls.own_goals,
                   mls.duration_seconds, mls.overtime_seconds, )";
        constexpr auto kAnalyticsTables = R"(
            FROM Matches m
            JOIN MatchPlayers me ON me.match_id = m.id AND me.primary_id = ?1
            LEFT JOIN MatchPlayerStats mps ON mps.match_id = m.id AND mps.primary_id = ?1
            LEFT JOIN MatchLocalStats mls ON mls.match_id = m.id
            LEFT JOIN MatchAnalytics ma ON ma.match_id = m.id
            WHERE COALESCE(m.result_pending, 0) = 0
        )";
    }

    std::vector<AnalyticsMatchRow> HistoryRepository::GetAnalyticsMatches(sqlite::Connection& db, const std::string& primaryId, int limit) {
        std::vector<AnalyticsMatchRow> rows;
        if (primaryId.empty() || !db.IsOpen()) return rows;
        static const std::string sql = kAnalyticsColumns + "ma.data" + kAnalyticsTables +
                                       " ORDER BY m.timestamp DESC, m.id DESC LIMIT ?2;";
        sqlite::Statement stmt(db, sql);
        stmt.Bind(1, primaryId);
        stmt.Bind(2, limit > 0 ? limit : 100);
        while (stmt.Step())
            rows.push_back(ReadAnalyticsRow(stmt));
        return rows;
    }

    std::vector<AnalyticsMatchRow> HistoryRepository::GetAnalysisHistory(sqlite::Connection& db, const std::string& primaryId,
                                                                         const AnalyticsWindow& window) {
        std::vector<AnalyticsMatchRow> rows;
        if (primaryId.empty() || !db.IsOpen()) return rows;
        // Player totals retain hit counts. The per-hit coordinates dominate long histories.
        static const std::string sql = kAnalyticsColumns +
                                       "CASE WHEN ?5 THEN ma.data WHEN json_valid(ma.data) THEN json_remove(ma.data, '$.hits') END" +
                                       kAnalyticsTables + kAnalysisFilter + R"(
            AND me.id = (SELECT MIN(id) FROM MatchPlayers WHERE match_id=m.id AND primary_id=?1)
            ORDER BY m.timestamp, m.id;
        )";
        sqlite::Statement stmt(db, sql);
        stmt.Bind(1, primaryId);
        BindWindow(stmt, window);
        stmt.Bind(5, window.includeHits ? 1 : 0);
        while (stmt.Step())
            rows.push_back(ReadAnalyticsRow(stmt));
        return rows;
    }

    std::optional<int> HistoryRepository::EstimateStuckRating(sqlite::Connection& db, const std::string& account, int64_t matchId, bool won) {
        sqlite::Statement row(db, "SELECT id FROM MatchPlayers WHERE match_id = ?1 AND primary_id = ?2 ORDER BY id LIMIT 1;");
        row.Bind(1, matchId);
        row.Bind(2, account);
        if (!row.Step()) return std::nullopt;
        const auto estimates = EstimateLegacyRuns(db, account);
        const auto found = estimates.find(row.Get<int64_t>(0));
        return found != estimates.end() && found->second.win == won ? found->second.post : std::nullopt;
    }

    bool HistoryRepository::GetMatchDetail(sqlite::Connection& db, int64_t matchId, MatchDetail& outDetail, const std::string& accountPrimaryId) {
        outDetail = {};
        if (matchId <= 0) return false;

        const char* matchSql = R"(
        SELECT id, CAST(strftime('%s', timestamp) AS INTEGER), arena,
               our_score, their_score, win, match_guid, playlist_id, gamemode, player_count, rating_owner,
               COALESCE(result_pending, 0), rating_generation IS NOT NULL,
               (SELECT primary_id FROM MatchPlayers WHERE match_id = ?1 ORDER BY id LIMIT 1)
        FROM Matches
        WHERE id = ?1;
    )";

        std::string ratingOwner, recorder;
        {
            sqlite::Statement matchStmt(db, matchSql);
            matchStmt.Bind(1, matchId);

            if (!matchStmt.Step()) {
                return false;
            }

            outDetail.found = true;
            outDetail.matchId = matchStmt.Get<int64_t>(0);
            outDetail.timestampUnix = matchStmt.Get<int64_t>(1);
            outDetail.arena = matchStmt.Get<std::string>(2);
            outDetail.hasScore = !matchStmt.IsNull(3) && !matchStmt.IsNull(4);
            outDetail.ourScore = matchStmt.Get<int>(3);
            outDetail.theirScore = matchStmt.Get<int>(4);
            outDetail.win = matchStmt.Get<int>(5) != 0;
            outDetail.matchGuid = matchStmt.Get<std::string>(6);
            outDetail.playlistId = matchStmt.IsNull(7) ? -1 : matchStmt.Get<int>(7);
            outDetail.gamemode = matchStmt.Get<std::string>(8);
            outDetail.playlist = DescribeMatchPlaylist(matchStmt, 8, 9, 7, outDetail.ranked);
            ratingOwner = matchStmt.Get<std::string>(10);
            outDetail.pending = matchStmt.Get<bool>(11);
            outDetail.ratingTracked = matchStmt.Get<bool>(12);
            recorder = ratingOwner.empty() ? matchStmt.Get<std::string>(13) : ratingOwner;
        }

        if (!outDetail.matchGuid.empty()) {
            const char* bcSql =
                "SELECT ballchasing_id, ballchasing_url FROM ReplayUploads WHERE match_guid = ?1 AND ballchasing_url IS NOT NULL AND ballchasing_url != '' ORDER BY id DESC LIMIT 1;";
            sqlite::Statement bcStmt(db, bcSql);
            bcStmt.Bind(1, outDetail.matchGuid);
            if (bcStmt.Step()) {
                outDetail.ballchasingId = bcStmt.Get<std::string>(0);
                outDetail.ballchasingUrl = bcStmt.Get<std::string>(1);
            }
        }

        {
            const char* eventsSql = R"(
            SELECT event_type, observed_at_ms, match_clock_seconds, actor_id, actor_name,
                   secondary_id, secondary_name, team, value, ball_speed, source, event_key
            FROM MatchEvents WHERE match_id = ?1 ORDER BY observed_at_ms, id LIMIT 512;
        )";
            sqlite::Statement eventsStmt(db, eventsSql);
            eventsStmt.Bind(1, matchId);
            while (eventsStmt.Step()) {
                MatchJournalEvent e;
                e.type = eventsStmt.Get<std::string>(0);
                e.observedAtUnixMs = eventsStmt.Get<int64_t>(1);
                if (!eventsStmt.IsNull(2)) e.matchClockSeconds = eventsStmt.Get<double>(2);
                e.actorId = eventsStmt.Get<std::string>(3);
                e.actorName = eventsStmt.Get<std::string>(4);
                e.secondaryId = eventsStmt.Get<std::string>(5);
                e.secondaryName = eventsStmt.Get<std::string>(6);
                if (!eventsStmt.IsNull(7)) e.team = eventsStmt.Get<int>(7);
                if (!eventsStmt.IsNull(8)) e.value = eventsStmt.Get<double>(8);
                if (!eventsStmt.IsNull(9)) e.ballSpeed = eventsStmt.Get<double>(9);
                e.source = eventsStmt.Get<std::string>(10);
                e.eventKey = eventsStmt.Get<std::string>(11);
                outDetail.events.push_back(std::move(e));
            }
        }

        {
            const char* localSql =
                "SELECT duration_seconds, overtime_seconds, boost_collected, demoed, crossbars, "
                "hardest_crossbar, max_ball_speed, own_goals FROM MatchLocalStats WHERE match_id = ?1;";
            sqlite::Statement localStmt(db, localSql);
            localStmt.Bind(1, matchId);
            if (localStmt.Step()) {
                outDetail.hasLocalStats = true;
                if (!localStmt.IsNull(0)) {
                    outDetail.durationSeconds = static_cast<float>(localStmt.Get<double>(0));
                }
                if (!localStmt.IsNull(1)) {
                    outDetail.overtimeSeconds = static_cast<float>(localStmt.Get<double>(1));
                }
                MatchLocalStatsRow lstats;
                lstats.boostCollected = localStmt.Get<int>(2);
                lstats.demoed = localStmt.Get<int>(3);
                lstats.crossbars = localStmt.Get<int>(4);
                if (!localStmt.IsNull(5)) {
                    lstats.hardestCrossbar = static_cast<float>(localStmt.Get<double>(5));
                }
                if (!localStmt.IsNull(6)) {
                    lstats.maxBallSpeed = static_cast<float>(localStmt.Get<double>(6));
                }
                lstats.ownGoals = localStmt.Get<int>(7);
                outDetail.localStats = lstats;
            }
        }

        {
            const char* analyticsSql = "SELECT data FROM MatchAnalytics WHERE match_id = ?1;";
            sqlite::Statement analyticsStmt(db, analyticsSql);
            analyticsStmt.Bind(1, matchId);
            if (analyticsStmt.Step()) {
                std::string text = analyticsStmt.Get<std::string>(0);
                auto parsed = nlohmann::json::parse(text, nullptr, false);
                if (!parsed.is_discarded()) {
                    outDetail.analytics = MatchAnalyticsFromJson(parsed);
                }
            }
        }

        const std::string tierKey = TierPlaylistKey(outDetail.playlistId, outDetail.gamemode);
        std::string playersSql = std::string("SELECT me.primary_id, me.name, COALESCE(me.team, 0),"
                                             "me.mmr, COALESCE(me.is_opponent, 0), ") +
                                 kJoinedRatingColumns;
        playersSql += ", mps.match_id, mps.score, mps.goals, mps.assists, mps.saves, mps.shots, mps.demos,"
                      "mps.touches, mps.car_touches, mps.max_goal_speed, mps.fastest_goal_time";
        playersSql += std::string(" FROM MatchPlayers me JOIN Matches m ON m.id = me.match_id ") + kRatingJoin;
        playersSql += " LEFT JOIN MatchPlayerStats mps ON mps.match_id = me.match_id AND mps.primary_id = me.primary_id"
                      " WHERE me.match_id = ?1 ORDER BY COALESCE(me.is_opponent, 0), me.id;";

        std::vector<MatchDetailPlayer> allPlayers;
        {
            sqlite::Statement playerStmt(db, playersSql);
            playerStmt.Bind(1, matchId);

            while (playerStmt.Step()) {
                MatchDetailPlayer p;
                p.primaryId = playerStmt.Get<std::string>(0);
                p.name = playerStmt.Get<std::string>(1);
                p.platform = PlatformFromPrimaryId(p.primaryId);
                p.team = playerStmt.Get<int>(2);
                p.isOpponent = playerStmt.Get<int>(4) != 0;
                if (playerStmt.IsNull(5)) {
                    p.mmr = AdaptLegacyRating({}, playerStmt.Get<std::optional<int>>(3)).after.value_or(0);
                    p.mmrStatus = HistoryRatingStatus::Legacy;
                } else if (const auto native = MatchRatingAttributions::ReadJoined(playerStmt, 5)) {
                    p.mmr = native->pre.mmr.value_or(0);
                    p.mmrStatus = SideStatus(native->pre);
                }
                p.tier = RankTiers::GetRankTierForPlaylistMmr(tierKey, p.mmr);
                if (!playerStmt.IsNull(17)) {
                    p.hasStats = true;
                    outDetail.hasPlayerStats = true;
                    p.score = playerStmt.Get<std::optional<int>>(18);
                    p.goals = playerStmt.Get<std::optional<int>>(19);
                    p.assists = playerStmt.Get<std::optional<int>>(20);
                    p.saves = playerStmt.Get<std::optional<int>>(21);
                    p.shots = playerStmt.Get<std::optional<int>>(22);
                    p.demos = playerStmt.Get<std::optional<int>>(23);
                    p.touches = playerStmt.Get<std::optional<int>>(24);
                    p.carTouches = playerStmt.Get<std::optional<int>>(25);
                    p.maxGoalSpeed = playerStmt.Get<std::optional<float>>(26);
                    p.fastestGoalTime = playerStmt.Get<std::optional<float>>(27);
                }
                allPlayers.push_back(std::move(p));
            }
        }

        auto hasPlayerInMatch = [&](const std::string& pid) {
            if (pid.empty()) return false;
            return std::any_of(allPlayers.begin(), allPlayers.end(), [&](const MatchDetailPlayer& p) {
                return p.primaryId == pid;
            });
        };

        std::string resolvedAccount;
        if (hasPlayerInMatch(accountPrimaryId)) {
            resolvedAccount = accountPrimaryId;
        } else if (hasPlayerInMatch(ratingOwner)) {
            resolvedAccount = std::move(ratingOwner);
        }

        if (resolvedAccount.empty()) {
            const char* inferSql = R"(
            SELECT mp.primary_id
            FROM MatchPlayers mp
            WHERE mp.match_id = ?1 AND COALESCE(mp.is_opponent, 0) = 0 AND mp.primary_id != ''
            ORDER BY (SELECT COUNT(*) FROM MatchPlayers all_mp WHERE all_mp.primary_id = mp.primary_id) DESC,
                     mp.id ASC
            LIMIT 1;
        )";
            sqlite::Statement inferStmt(db, inferSql);
            inferStmt.Bind(1, matchId);
            if (inferStmt.Step()) {
                resolvedAccount = inferStmt.Get<std::string>(0);
            }
        }
        outDetail.accountPrimaryId = resolvedAccount;
        const bool opposite = std::any_of(allPlayers.begin(), allPlayers.end(), [&](const auto& player) {
            return player.isOpponent && !resolvedAccount.empty() && player.primaryId == resolvedAccount;
        });
        if (opposite) {
            if (!outDetail.pending) outDetail.win = !outDetail.win;
            std::swap(outDetail.ourScore, outDetail.theirScore);
        }
        outDetail.canSetResult = outDetail.pending && !opposite && !resolvedAccount.empty() && resolvedAccount == recorder;
        if (opposite || (!resolvedAccount.empty() && resolvedAccount != recorder)) {
            outDetail.hasLocalStats = false;
            outDetail.localStats.reset();
        }

        for (auto& p : allPlayers) {
            p.isMe = (!resolvedAccount.empty() && p.primaryId == resolvedAccount);
            p.isOpponent = p.isOpponent != opposite;
            if (!p.isMe && !resolvedAccount.empty() && !p.primaryId.empty() && p.primaryId.rfind("Unknown|", 0) != 0) {
                auto records = QueryEncounterRecords(db, resolvedAccount, p.primaryId, matchId);
                if (!records) throw std::runtime_error("Couldn't load match encounter records.");
                p.encounter = records->empty() ? PersonRecord{.primaryId = p.primaryId, .name = p.name}
                                               : std::move(records->front());
            }

            if (p.isOpponent) {
                outDetail.theirTeam.push_back(std::move(p));
            } else {
                outDetail.ourTeam.push_back(std::move(p));
            }
        }

        if (!resolvedAccount.empty()) {
            const std::string ratingSql = "WITH " + LegacyRatings("?2") + " SELECT me.mmr, " + kPreviousLegacyMmr + ", " +
                                          kJoinedRatingColumns + ", me.id FROM MatchPlayers me JOIN Matches m ON m.id = me.match_id " +
                                          kRatingJoin + " WHERE me.match_id = ?1 AND me.primary_id = ?2 ORDER BY me.id LIMIT 1;";
            sqlite::Statement ratingStmt(db, ratingSql);
            ratingStmt.Bind(1, matchId);
            ratingStmt.Bind(2, resolvedAccount);
            if (ratingStmt.Step()) {
                SetMatchRating(outDetail, ratingStmt, 0, 1, 2);
                const auto estimates = EstimateLegacyRuns(db, resolvedAccount);
                if (const auto found = estimates.find(ratingStmt.Get<int64_t>(14)); found != estimates.end()) {
                    ApplyLegacyEstimate(outDetail, found->second);
                    outDetail.win = found->second.win.value_or(outDetail.win);
                }
            }
        }

        return true;
    }

    bool HistoryRepository::GetMatchDetailByGuid(sqlite::Connection& db, const std::string& matchGuid, MatchDetail& outDetail, const std::string& accountPrimaryId) {
        outDetail = {};
        if (matchGuid.empty()) return false;

        int64_t matchId = 0;
        {
            const char* sql = "SELECT id FROM Matches WHERE match_guid = ?1 ORDER BY id DESC LIMIT 1;";
            sqlite::Statement stmt(db, sql);
            stmt.Bind(1, matchGuid);
            if (stmt.Step()) {
                matchId = stmt.Get<int64_t>(0);
            }
        }

        if (matchId <= 0) return false;
        return GetMatchDetail(db, matchId, outDetail, accountPrimaryId);
    }

} // namespace database::repository
