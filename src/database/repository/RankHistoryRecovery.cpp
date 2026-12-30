#include "RankHistoryRecovery.hpp"

#include "core/game/PlaylistMetadata.hpp"
#include "database/sqlite/Statement.hpp"
#include <algorithm>
#include <limits>
#include <utility>

namespace database::repository {
    namespace {
        using TrackedAccounts::RankObservation;

        // Match the owner as stored, not a roster member who happens to have the tracked ID.
        constexpr auto kSharedGaps = R"(
            FROM MatchRatingAttributions r
            JOIN MatchPlayers p ON p.id = r.player_row_id
            JOIN Matches m ON m.id = p.match_id AND m.rating_owner = p.primary_id
            JOIN MatchRatingAttributions n ON n.segment = r.segment AND n.ordinal = r.ordinal + 1
            JOIN MatchPlayers np ON np.id = n.player_row_id AND np.primary_id = p.primary_id
            JOIN Matches nm ON nm.id = np.match_id AND nm.rating_owner = np.primary_id
            WHERE m.rating_owner COLLATE NOCASE IN (?1, ?2)
              AND r.segment <> '' AND r.coverage = 1 AND n.coverage = 1
              AND r.post_state <> 2 AND n.pre_state <> 2 AND (r.post_state = 1 OR n.pre_state = 1)
              AND m.playlist_id = nm.playlist_id AND r.rating_key = n.rating_key
              AND m.result_pending = 0 AND nm.result_pending = 0 AND m.win IN (0,1) AND nm.win IN (0,1)
              AND m.rating_generation IS NOT NULL AND nm.rating_generation IS NOT NULL
              AND m.timestamp < nm.timestamp
        )";

        struct Game {
            MatchRatingWrite write;
            int64_t durationMs;
            int64_t rosterMmr;
            bool changed = false;
        };

        bool Consecutive(const MatchRatingWrite& prior, const MatchRatingWrite& next) {
            return prior.account == next.account && prior.matchGuid != next.matchGuid &&
                   prior.attribution.segment == next.attribution.segment &&
                   *next.attribution.ordinal - *prior.attribution.ordinal == 1 &&
                   (prior.capture.generation != next.capture.generation || next.capture.order - prior.capture.order == 1) &&
                   prior.endedAtUnixMs < next.endedAtUnixMs && !next.attribution.counterOriginJson;
        }

        bool ServerBoundary(const RatingEvidence& evidence, const std::string& scope) {
            return evidence.source == "ServerA" && evidence.scope == scope && evidence.count &&
                   *evidence.count <= (std::numeric_limits<int>::max)() &&
                   evidence.effectiveFromMs == evidence.effectiveToMs && *evidence.effectiveToMs <= evidence.receivedAtMs;
        }

        const RankObservation* SharedReading(const std::vector<RankObservation>& points, const std::string& canonicalId,
                                             const Game& prior, const Game& next, int64_t count) {
            const auto end = prior.write.endedAtUnixMs;
            const auto nextEnd = next.write.endedAtUnixMs;
            const auto& row = next.write.attribution;
            if (next.durationMs >= nextEnd - end) return nullptr;
            const RankObservation* reading = nullptr;
            // The history API truncates milliseconds. The whole second must fit between the two ends.
            auto it = std::ranges::upper_bound(points, end / 1000, {}, &RankObservation::observedAtUnix);
            for (; it != points.end() && it->observedAtUnix < nextEnd / 1000; ++it) {
                if (it->source != "OmniStats history" || it->matchesPlayed || it->playlistKey != row.ratingKey ||
                    it->mmr <= 0 || it->mmr > 10000 ||
                    (it->primaryId != canonicalId && TrackedAccounts::CanonicalRatingOwner(it->primaryId) != canonicalId)) continue;
                if (reading && it->mmr != reading->mmr) return nullptr;
                if (!reading) reading = &*it;
            }
            if (!reading) return nullptr;

            // An opening sample can be taken during play. Without one, require a known pre-game window.
            if (const auto& sample = row.pre.evidence) {
                const auto received = sample->rosterReceivedAtMs.value_or(sample->receivedAtMs);
                if (sample->source != "ServerA" || received <= end || received >= nextEnd ||
                    (sample->count && *sample->count != count) || sample->rosterMmr.value_or(*row.pre.mmr) != reading->mmr)
                    return nullptr;
            } else if (next.rosterMmr > 0) {
                // Older captures kept only the owner's roster MMR. It has no observation timestamp.
                if (next.rosterMmr != reading->mmr) return nullptr;
            } else if (next.durationMs <= 0 || reading->observedAtUnix >= (nextEnd - next.durationMs) / 1000) {
                return nullptr;
            }
            return reading;
        }

        void RecoverSpan(std::vector<Game>& span, const std::vector<RankObservation>& points, const std::string& canonicalId,
                         const std::string& scope, std::vector<MatchRatingWrite>& writes) {
            const auto& first = span.front().write;
            const auto& last = span.back().write;
            const auto& opening = *first.attribution.pre.evidence;
            const auto& closing = *last.attribution.post.evidence;
            if (!ServerBoundary(opening, scope) || !ServerBoundary(closing, scope) ||
                opening.receivedAtMs > first.endedAtUnixMs || closing.effectiveToMs != last.endedAtUnixMs ||
                *closing.count - *opening.count != static_cast<int64_t>(span.size())) return;

            int priorMmr = *first.attribution.pre.mmr;
            int64_t minChange = 0, maxChange = 0;
            for (size_t i = 0; i < span.size(); ++i) {
                auto& game = span[i];
                auto& post = game.write.attribution.post;
                const auto before = *opening.count + static_cast<int64_t>(i);
                // Use the reconciler's placement and established movement limits between real readings.
                const int limit = before < 15 ? 65 : 20;
                minChange += *game.write.outcome ? 1 : -limit;
                maxChange += *game.write.outcome ? limit : -1;
                if (i + 1 < span.size()) {
                    auto& next = span[i + 1];
                    const auto* point = SharedReading(points, canonicalId, game, next, before + 1);
                    if (!point) continue;
                    const auto end = game.write.endedAtUnixMs;
                    post = {RatingSideState::Observed, point->mmr,
                            RatingEvidence{.source = opening.source, .receivedAtMs = point->observedAtUnix * 1000, .count = before + 1, .scope = scope, .effectiveFromMs = end, .effectiveToMs = end}};
                    auto& pre = next.write.attribution.pre;
                    auto sample = std::move(pre);
                    pre = post;
                    if (sample.evidence) {
                        pre.evidence->rosterMmr = sample.evidence->rosterMmr.value_or(*sample.mmr);
                        pre.evidence->rosterReceivedAtMs = sample.evidence->rosterReceivedAtMs.value_or(sample.evidence->receivedAtMs);
                    }
                    game.changed = next.changed = true;
                }
                const int delta = *post.mmr - priorMmr;
                if (delta < minChange || delta > maxChange) return;
                priorMmr = *post.mmr;
                minChange = maxChange = 0;
            }
            for (auto& game : span) {
                if (game.changed) writes.push_back(std::move(game.write));
            }
        }
    }

    bool HasRankHistoryEstimates(sqlite::Connection& db, const std::string& canonicalId) {
        if (canonicalId.empty() || TrackedAccounts::CanonicalRatingOwner(canonicalId) != canonicalId) return false;
        static const auto sql = std::string("SELECT r.rating_key, m.playlist_id ") + kSharedGaps;
        sqlite::Statement gaps(db, sql);
        gaps.Bind(1, canonicalId);
        gaps.Bind(2, canonicalId + "|0");
        while (gaps.Step()) {
            const int bucket = PlaylistMetadata::UniqueRankBucket(gaps.Get<std::string>(0));
            if (bucket > 0 && gaps.Get<int>(1) == bucket) return true;
        }
        return false;
    }

    std::vector<MatchRatingWrite> RecoverRankHistory(sqlite::Connection& db, const std::string& canonicalId,
                                                     const TrackedAccounts::RankHistoryByPlaylist& history) {
        std::vector<MatchRatingWrite> writes;
        if (history.empty() || canonicalId.empty() || TrackedAccounts::CanonicalRatingOwner(canonicalId) != canonicalId) return writes;

        // Load only spans overlapping the history, including their enclosing observations. Keep unrelated
        // matches in chronological order as barriers, even when they have no native rating data.
        static const auto sql = std::string(R"(
            WITH gaps AS (
                SELECT m.timestamp AS ended, nm.timestamp AS next_end, r.segment,
                       r.ordinal - ROW_NUMBER() OVER (PARTITION BY r.segment ORDER BY r.ordinal) AS run
        )") + kSharedGaps + R"(
                  AND m.playlist_id = ?3 AND r.rating_key = ?4
            ), spans AS (
                SELECT MIN(ended) AS first, MAX(next_end) AS last
                FROM gaps GROUP BY segment, run
                HAVING unixepoch(first, 'subsec') < ?6 AND unixepoch(last, 'subsec') > ?5
            )
            SELECT m.match_guid, m.rating_owner, m.rating_generation, m.rating_order, m.win,
                   CAST(ROUND(unixepoch(m.timestamp, 'subsec') * 1000) AS INTEGER),
                   CAST(ROUND(s.duration_seconds * 1000) AS INTEGER), COUNT(*) OVER (PARTITION BY m.timestamp), p.mmr,
        )" + kJoinedRatingColumns +
                                R"(
            FROM Matches m
            LEFT JOIN MatchPlayers p ON p.match_id = m.id AND p.primary_id = m.rating_owner
                AND m.rating_owner COLLATE NOCASE IN (?1, ?2) AND m.playlist_id = ?3
                AND m.rating_generation <> '' AND m.rating_order > 0 AND m.match_guid <> ''
                AND m.result_pending = 0 AND m.win IN (0,1)
            LEFT JOIN MatchRatingAttributions r ON r.player_row_id = p.id AND r.rating_key = ?4
                AND r.segment <> '' AND r.coverage = 1 AND r.pending_outcome_json IS NULL
            LEFT JOIN MatchLocalStats s ON s.match_id = m.id
            WHERE m.timestamp BETWEEN (SELECT MIN(first) FROM spans) AND (SELECT MAX(last) FROM spans)
            ORDER BY m.timestamp;
        )";
        sqlite::Statement rows(db, sql);
        const auto localId = canonicalId + "|0";
        std::vector<Game> span;
        for (const auto& [key, points] : history) {
            const int bucket = PlaylistMetadata::UniqueRankBucket(key);
            if (bucket <= 0 || points.empty() || !std::ranges::is_sorted(points, {}, &RankObservation::observedAtUnix)) continue;
            const auto scope = std::to_string(bucket);
            rows.Reset();
            rows.Bind(1, canonicalId);
            rows.Bind(2, localId);
            rows.Bind(3, bucket);
            rows.Bind(4, key);
            rows.Bind(5, points.front().observedAtUnix);
            rows.Bind(6, points.back().observedAtUnix);
            span.clear();
            while (rows.Step()) {
                auto facts = MatchRatingAttributions::ReadJoined(rows, 9);
                const auto end = rows.Get<int64_t>(5);
                if (!facts || end <= 0 || rows.Get<int>(7) != 1) {
                    span.clear();
                    continue;
                }
                MatchRatingWrite write{{rows.Get<std::string>(2), rows.Get<int64_t>(3)}, rows.Get<std::string>(0), rows.Get<std::string>(1), std::move(*facts), {}, true, end, rows.Get<bool>(4)};
                if (write.attribution.pre.state == RatingSideState::Observed) {
                    span.clear();
                } else if (span.empty() || !Consecutive(span.back().write, write)) {
                    span.clear();
                    continue;
                }
                const bool closed = write.attribution.post.state == RatingSideState::Observed;
                span.push_back({std::move(write), rows.Get<int64_t>(6), rows.Get<int64_t>(8)});
                if (closed) {
                    if (span.size() > 1) RecoverSpan(span, points, canonicalId, scope, writes);
                    span.clear();
                }
            }
        }
        return writes;
    }

} // namespace database::repository
