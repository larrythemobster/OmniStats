#include "MatchRatingAttributions.hpp"

#include "database/sqlite/Connection.hpp"
#include <limits>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace database::repository {
    namespace {
        using json = nlohmann::json;
        constexpr int kEvidenceVersion = 1;

        bool ValidSide(const RatingSide& side, bool isPre) {
            if (side.state == RatingSideState::Pending) return !side.mmr && !side.evidence;
            if (!side.mmr || *side.mmr <= 0) return false;
            if (!side.evidence) return side.state == RatingSideState::Estimated;

            const auto& evidence = *side.evidence;
            if (evidence.source.empty() || evidence.receivedAtMs <= 0 ||
                (evidence.count && *evidence.count < 0)) return false;
            if (evidence.rosterMmr.has_value() != evidence.rosterReceivedAtMs.has_value() ||
                (evidence.rosterMmr && (!isPre || *evidence.rosterMmr <= 0 || *evidence.rosterReceivedAtMs <= 0))) {
                return false;
            }
            if (side.state == RatingSideState::Estimated) {
                return isPre && evidence.scope.empty() && !evidence.effectiveFromMs && !evidence.effectiveToMs;
            }
            return side.state == RatingSideState::Observed && !evidence.scope.empty() &&
                   evidence.effectiveFromMs && evidence.effectiveToMs && *evidence.effectiveFromMs > 0 &&
                   *evidence.effectiveFromMs <= *evidence.effectiveToMs;
        }

        std::string EncodeEvidence(const RatingEvidence& e) {
            json value{{"v", kEvidenceVersion}, {"source", e.source}, {"receivedAtMs", e.receivedAtMs}};
            if (e.count) value["count"] = *e.count;
            if (!e.scope.empty()) value["scope"] = e.scope;
            if (e.effectiveFromMs) value["effectiveFromMs"] = *e.effectiveFromMs;
            if (e.effectiveToMs) value["effectiveToMs"] = *e.effectiveToMs;
            if (e.rosterMmr) value["rosterMmr"] = *e.rosterMmr;
            if (e.rosterReceivedAtMs) value["rosterReceivedAtMs"] = *e.rosterReceivedAtMs;
            return value.dump();
        }

        bool DecodeInteger(const json& value, const char* key, std::optional<int64_t>& out) {
            const auto it = value.find(key);
            if (it == value.end()) return true;
            if (!it->is_number_integer() || (it->is_number_unsigned() &&
                                             it->get<uint64_t>() > static_cast<uint64_t>((std::numeric_limits<int64_t>::max)()))) return false;
            out = it->get<int64_t>();
            return true;
        }

        std::optional<RatingEvidence> DecodeEvidence(const std::string& encoded) {
            const auto value = json::parse(encoded, nullptr, false);
            if (!value.is_object()) return {};
            const auto source = value.find("source");
            const auto scope = value.find("scope");
            std::optional<int64_t> version, receivedAtMs, rosterMmr;
            RatingEvidence e;
            if (source == value.end() || !source->is_string() || (scope != value.end() && !scope->is_string()) ||
                !DecodeInteger(value, "v", version) || version != kEvidenceVersion ||
                !DecodeInteger(value, "receivedAtMs", receivedAtMs) || !receivedAtMs ||
                !DecodeInteger(value, "count", e.count) ||
                !DecodeInteger(value, "effectiveFromMs", e.effectiveFromMs) ||
                !DecodeInteger(value, "effectiveToMs", e.effectiveToMs) ||
                !DecodeInteger(value, "rosterMmr", rosterMmr) ||
                !DecodeInteger(value, "rosterReceivedAtMs", e.rosterReceivedAtMs) ||
                (rosterMmr && (*rosterMmr <= 0 || *rosterMmr > (std::numeric_limits<int>::max)()))) return {};
            e.source = source->get<std::string>();
            e.receivedAtMs = *receivedAtMs;
            if (rosterMmr) e.rosterMmr = static_cast<int>(*rosterMmr);
            if (scope != value.end()) e.scope = scope->get<std::string>();
            return e;
        }

        template <typename Values>
        std::optional<RatingSide> ReadSide(const Values& stmt, int column, bool isPre) {
            if (stmt.ColumnType(column) != SQLITE_INTEGER) return {};
            const auto state = stmt.template Get<int64_t>(column);
            if (state < 0 || state > static_cast<int>(RatingSideState::Observed)) return {};
            RatingSide side{.state = static_cast<RatingSideState>(state)};
            if (!stmt.IsNull(column + 1)) {
                if (stmt.ColumnType(column + 1) != SQLITE_INTEGER) return {};
                const int64_t mmr = stmt.template Get<int64_t>(column + 1);
                if (mmr <= 0 || mmr > (std::numeric_limits<int>::max)()) return {};
                side.mmr = static_cast<int>(mmr);
            }
            if (!stmt.IsNull(column + 2)) {
                if (stmt.ColumnType(column + 2) != SQLITE_TEXT) return {};
                side.evidence = DecodeEvidence(stmt.template Get<std::string>(column + 2));
                if (!side.evidence) return {};
            }
            if (!ValidSide(side, isPre)) return {};
            return side;
        }

        void BindSide(sqlite::Statement& stmt, int index, const RatingSide& side) {
            stmt.Bind(index, static_cast<int>(side.state));
            stmt.Bind(index + 1, side.mmr);
            if (side.evidence)
                stmt.Bind(index + 2, EncodeEvidence(*side.evidence));
            else
                stmt.BindNull(index + 2);
        }

        std::optional<RatingDelta> Subtract(std::optional<int> before, std::optional<int> after, bool estimated) {
            if (!before || !after) return {};
            return RatingDelta{*after - *before, estimated};
        }

        bool Comparable(const RatingEvidence& pre, const RatingEvidence& post) {
            return pre.source == post.source && pre.scope == post.scope &&
                   pre.count && post.count && *post.count - *pre.count == 1;
        }

        struct SqlValues {
            sqlite3_value** values;

            int ColumnType(int i) const {
                return sqlite3_value_type(values[i]);
            }
            bool IsNull(int i) const {
                return ColumnType(i) == SQLITE_NULL;
            }

            template <typename T>
            T Get(int i) const {
                if constexpr (std::is_same_v<T, std::string>) {
                    const auto* text = reinterpret_cast<const char*>(sqlite3_value_text(values[i]));
                    return text ? std::string(text, sqlite3_value_bytes(values[i])) : std::string{};
                } else {
                    return static_cast<T>(sqlite3_value_int64(values[i]));
                }
            }
        };
    }

    void RatingSide::SetEstimatedMmr(int value) {
        if (state != RatingSideState::Estimated || value <= 0)
            throw std::invalid_argument("Expected a positive MMR for an estimated rating side");
        // An estimated pre without an explicit roster pair still holds the original sample.
        if (evidence && !evidence->rosterMmr && mmr != value) {
            evidence->rosterMmr = mmr;
            evidence->rosterReceivedAtMs = evidence->receivedAtMs;
        }
        mmr = value;
    }

    std::optional<RatingDelta> MatchRatingDelta(const MatchRatingAttribution& row) {
        if (!row.segment || !row.ordinal || !row.coverage || row.coverage == RatingCoverage::ClosedGap ||
            !row.pre.mmr || !row.post.mmr) return {};
        const bool estimated = row.pre.state == RatingSideState::Estimated || row.post.state == RatingSideState::Estimated;
        if (!estimated &&
            (row.coverage != RatingCoverage::Covered || !row.pre.evidence || !row.post.evidence ||
             !Comparable(*row.pre.evidence, *row.post.evidence))) return {};
        return Subtract(row.pre.mmr, row.post.mmr, estimated);
    }

    LegacyRating AdaptLegacyRating(std::optional<int> previous, std::optional<int> current) {
        if (previous && *previous <= 0) previous.reset();
        if (current && *current <= 0) current.reset();
        return {previous, current, Subtract(previous, current, false)};
    }

    void RegisterMatchRatingDelta(sqlite::Connection& db) {
        const auto delta = [](sqlite3_context* context, int, sqlite3_value** args) {
            try {
                const SqlValues values{args};
                std::optional<RatingDelta> result;
                if (values.IsNull(0)) {
                    result = AdaptLegacyRating(values.Get<int>(10), values.Get<int>(11)).delta;
                } else if (auto pre = ReadSide(values, 4, true), post = ReadSide(values, 7, false); pre && post) {
                    MatchRatingAttribution row;
                    if (!values.IsNull(1)) row.segment = values.Get<std::string>(1);
                    if (!values.IsNull(2)) row.ordinal = values.Get<int64_t>(2);
                    if (!values.IsNull(3)) row.coverage = static_cast<RatingCoverage>(values.Get<int>(3));
                    row.pre = std::move(*pre);
                    row.post = std::move(*post);
                    result = MatchRatingDelta(row);
                }
                if (result) sqlite3_result_int(context, result->value);
            } catch (const std::bad_alloc&) {
                sqlite3_result_error_nomem(context);
            }
        };
        const int result = sqlite3_create_function_v2(db.Handle(), "match_rating_delta", 12, SQLITE_UTF8 | SQLITE_DETERMINISTIC,
                                                      nullptr, delta, nullptr, nullptr, nullptr);
        if (result != SQLITE_OK) throw std::runtime_error(sqlite3_errmsg(db.Handle()));
    }

    namespace {
        void WriteRow(sqlite::Statement& stmt, int64_t playerRowId, const MatchRatingAttribution& row) {
            if (!ValidSide(row.pre, true) || !ValidSide(row.post, false)) {
                throw std::invalid_argument("Invalid match rating side");
            }
            stmt.Reset();
            stmt.Bind(1, playerRowId);
            stmt.Bind(2, row.ratingKey);
            stmt.Bind(3, row.segment);
            stmt.Bind(4, row.ordinal);
            if (row.coverage)
                stmt.Bind(5, static_cast<int>(*row.coverage));
            else
                stmt.BindNull(5);
            stmt.Bind(6, row.counterOriginJson);
            stmt.Bind(7, row.pendingOutcomeJson);
            BindSide(stmt, 8, row.pre);
            BindSide(stmt, 11, row.post);
            stmt.Execute();
        }
    }

    std::string EncodeRatingEvidence(const RatingEvidence& evidence) {
        return EncodeEvidence(evidence);
    }

    std::optional<RatingEvidence> DecodeRatingEvidence(const std::string& json) {
        return DecodeEvidence(json);
    }

    MatchRatingAttributions::MatchRatingAttributions(sqlite::Connection& db) : m_db(db) {}

    void MatchRatingAttributions::Insert(int64_t playerRowId, const MatchRatingAttribution& row) {
        if (!m_insert) m_insert.emplace(m_db, R"(
            INSERT INTO MatchRatingAttributions (player_row_id, rating_key, segment, ordinal, coverage,
                counter_origin_json, pending_outcome_json, pre_state, pre_mmr, pre_evidence_json,
                post_state, post_mmr, post_evidence_json)
            VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);
        )");
        WriteRow(*m_insert, playerRowId, row);
    }

    void MatchRatingAttributions::Update(int64_t playerRowId, const MatchRatingAttribution& row) {
        if (!m_update) m_update.emplace(m_db, R"(
            UPDATE MatchRatingAttributions
            SET rating_key = ?2, segment = ?3, ordinal = ?4, coverage = ?5, counter_origin_json = ?6,
                pending_outcome_json = ?7, pre_state = ?8, pre_mmr = ?9, pre_evidence_json = ?10,
                post_state = ?11, post_mmr = ?12, post_evidence_json = ?13
            WHERE player_row_id = ?1;
        )");
        WriteRow(*m_update, playerRowId, row);
    }

    std::optional<MatchRatingAttribution> MatchRatingAttributions::Read(sqlite::Connection& db, int64_t playerRowId) {
        const std::string sql = std::string("SELECT ") + kJoinedRatingColumns + R"(
            FROM MatchRatingAttributions r
            JOIN MatchPlayers p ON p.id = r.player_row_id
            JOIN Matches m ON m.id = p.match_id
            WHERE r.player_row_id = ? AND m.rating_generation IS NOT NULL;
        )";
        sqlite::Statement stmt(db, sql);
        stmt.Bind(1, playerRowId);
        if (!stmt.Step()) return {};
        return ReadJoined(stmt, 0);
    }

    std::optional<MatchRatingAttribution> MatchRatingAttributions::ReadJoined(const sqlite::Statement& stmt, int column) {
        if (stmt.IsNull(column)) return {};
        const bool roster = stmt.IsNull(column + 1);
        auto pre = ReadSide(stmt, column + 6, true);
        auto post = ReadSide(stmt, column + 9, false);
        if (!pre || !post) return {};
        return MatchRatingAttribution{
            .ratingKey = stmt.Get<std::string>(column),
            .segment = stmt.Get<std::optional<std::string>>(column + 1),
            .ordinal = stmt.Get<std::optional<int64_t>>(column + 2),
            .coverage = roster ? std::nullopt : std::optional{static_cast<RatingCoverage>(stmt.Get<int>(column + 3))},
            .counterOriginJson = stmt.Get<std::optional<std::string>>(column + 4),
            .pendingOutcomeJson = stmt.Get<std::optional<std::string>>(column + 5),
            .pre = std::move(*pre),
            .post = std::move(*post),
        };
    }

    std::optional<RatingSide> MatchRatingAttributions::ReadPre(const sqlite::Statement& stmt, int column) {
        return ReadSide(stmt, column, true);
    }
}
