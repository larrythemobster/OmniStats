#pragma once

#include "database/sqlite/Statement.hpp"
#include <optional>

namespace database::repository {

    enum class RatingSideState { Pending,
                                 Estimated,
                                 Observed };
    enum class RatingCoverage { Open,
                                Covered,
                                ClosedGap };

    // Evidence v1: source and receivedAtMs identify the sample; scope and the effective interval identify a boundary.
    struct RatingEvidence {
        std::string source;
        int64_t receivedAtMs = 0;
        std::optional<int64_t> count;
        std::string scope;
        std::optional<int64_t> effectiveFromMs;
        std::optional<int64_t> effectiveToMs;
        std::optional<int> rosterMmr;
        std::optional<int64_t> rosterReceivedAtMs;

        bool operator==(const RatingEvidence&) const = default;
    };

    struct RatingSide {
        RatingSideState state = RatingSideState::Pending;
        std::optional<int> mmr;
        std::optional<RatingEvidence> evidence;

        void SetEstimatedMmr(int value);
        bool operator==(const RatingSide&) const = default;
    };

    struct MatchRatingAttribution {
        std::string ratingKey;
        std::optional<std::string> segment;
        std::optional<int64_t> ordinal;
        std::optional<RatingCoverage> coverage;
        std::optional<std::string> counterOriginJson;
        std::optional<std::string> pendingOutcomeJson;
        RatingSide pre;
        RatingSide post;

        bool operator==(const MatchRatingAttribution&) const = default;
    };

    struct RatingDelta {
        int value;
        bool estimated;
    };

    struct LegacyRating {
        std::optional<int> before;
        std::optional<int> after;
        std::optional<RatingDelta> delta;
    };

    inline constexpr auto kJoinedRatingColumns =
        "r.rating_key, r.segment, r.ordinal, r.coverage, r.counter_origin_json, r.pending_outcome_json,"
        " r.pre_state, r.pre_mmr, r.pre_evidence_json, r.post_state, r.post_mmr, r.post_evidence_json";

    std::optional<RatingDelta> MatchRatingDelta(const MatchRatingAttribution& row);
    LegacyRating AdaptLegacyRating(std::optional<int> previous, std::optional<int> current);
    void RegisterMatchRatingDelta(sqlite::Connection& db);
    std::string EncodeRatingEvidence(const RatingEvidence& evidence);
    std::optional<RatingEvidence> DecodeRatingEvidence(const std::string& json);

    class MatchRatingAttributions {
      public:
        explicit MatchRatingAttributions(sqlite::Connection& db);
        void Insert(int64_t playerRowId, const MatchRatingAttribution& row);
        void Update(int64_t playerRowId, const MatchRatingAttribution& row);
        static std::optional<MatchRatingAttribution> Read(sqlite::Connection& db, int64_t playerRowId);
        static std::optional<MatchRatingAttribution> ReadJoined(const sqlite::Statement& stmt, int column);
        static std::optional<RatingSide> ReadPre(const sqlite::Statement& stmt, int column);

      private:
        sqlite::Connection& m_db;
        std::optional<sqlite::Statement> m_insert;
        std::optional<sqlite::Statement> m_update;
    };

} // namespace database::repository
