#include "MatchRatingAttributions.hpp"

#include <limits>
#include <nlohmann/json.hpp>
#include <stdexcept>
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

        std::optional<RatingSide> ReadSide(const sqlite::Statement& stmt, int column, bool isPre) {
            if (stmt.ColumnType(column) != SQLITE_INTEGER) return {};
            const auto state = stmt.Get<int64_t>(column);
            if (state < 0 || state > static_cast<int>(RatingSideState::Observed)) return {};
            RatingSide side{.state = static_cast<RatingSideState>(state)};
            if (!stmt.IsNull(column + 1)) {
                if (stmt.ColumnType(column + 1) != SQLITE_INTEGER) return {};
                const int64_t mmr = stmt.Get<int64_t>(column + 1);
                if (mmr <= 0 || mmr > (std::numeric_limits<int>::max)()) return {};
                side.mmr = static_cast<int>(mmr);
            }
            if (!stmt.IsNull(column + 2)) {
                if (stmt.ColumnType(column + 2) != SQLITE_TEXT) return {};
                side.evidence = DecodeEvidence(stmt.Get<std::string>(column + 2));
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
    }

    MatchRatingAttributions::MatchRatingAttributions(sqlite::Connection& db)
        : m_insert(db, R"(
            INSERT INTO MatchRatingAttributions (player_row_id, rating_key, segment, ordinal, coverage,
                counter_origin_json, pending_outcome_json, pre_state, pre_mmr, pre_evidence_json,
                post_state, post_mmr, post_evidence_json)
            VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);
        )") {}

    void MatchRatingAttributions::Insert(int64_t playerRowId, const MatchRatingAttribution& row) {
        if (!ValidSide(row.pre, true) || !ValidSide(row.post, false)) {
            throw std::invalid_argument("Invalid match rating side");
        }
        m_insert.Reset();
        m_insert.Bind(1, playerRowId);
        m_insert.Bind(2, row.ratingKey);
        m_insert.Bind(3, row.segment);
        m_insert.Bind(4, row.ordinal);
        if (row.coverage)
            m_insert.Bind(5, static_cast<int>(*row.coverage));
        else
            m_insert.BindNull(5);
        m_insert.Bind(6, row.counterOriginJson);
        m_insert.Bind(7, row.pendingOutcomeJson);
        BindSide(m_insert, 8, row.pre);
        BindSide(m_insert, 11, row.post);
        m_insert.Execute();
    }

    std::optional<MatchRatingAttribution> MatchRatingAttributions::Read(sqlite::Connection& db, int64_t playerRowId) {
        sqlite::Statement stmt(db, R"(
            SELECT r.rating_key, r.segment, r.ordinal, r.coverage, r.counter_origin_json, r.pending_outcome_json,
                r.pre_state, r.pre_mmr, r.pre_evidence_json, r.post_state, r.post_mmr, r.post_evidence_json
            FROM MatchRatingAttributions r
            JOIN MatchPlayers p ON p.id = r.player_row_id
            JOIN Matches m ON m.id = p.match_id
            WHERE r.player_row_id = ? AND m.rating_generation IS NOT NULL;
        )");
        stmt.Bind(1, playerRowId);
        if (!stmt.Step()) return {};
        const bool roster = stmt.IsNull(1);
        auto pre = ReadSide(stmt, 6, true);
        auto post = ReadSide(stmt, 9, false);
        if (!pre || !post) return {};
        return MatchRatingAttribution{
            .ratingKey = stmt.Get<std::string>(0),
            .segment = stmt.Get<std::optional<std::string>>(1),
            .ordinal = stmt.Get<std::optional<int64_t>>(2),
            .coverage = roster ? std::nullopt : std::optional{static_cast<RatingCoverage>(stmt.Get<int>(3))},
            .counterOriginJson = stmt.Get<std::optional<std::string>>(4),
            .pendingOutcomeJson = stmt.Get<std::optional<std::string>>(5),
            .pre = std::move(*pre),
            .post = std::move(*post),
        };
    }
}
