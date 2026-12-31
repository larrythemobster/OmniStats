#pragma once

#include "LiveMatchStoreTestAccess.hpp"
#include "core/state/SessionState.hpp"
#include <span>

inline std::vector<float> RawGraphValues(const GraphSeries* series) {
    std::vector<float> values;
    if (series) {
        values.reserve(series->raw.size());
        for (const auto& sample : series->raw)
            values.push_back(static_cast<float>(sample.mmr));
    }
    return values;
}

inline void AddGraphFixtureMatch(MatchState& match, const std::string& account, const std::string& playlist,
                                 std::string guid, int mmr, int64_t ordinal, std::optional<int> delta = {},
                                 int opening = 0, const std::string& segment = "fixture", bool estimated = false) {
    using namespace database::repository;
    const auto observed = [&](int value, int64_t count) {
        return RatingSide{RatingSideState::Observed, value, RatingEvidence{.source = "Tracker", .receivedAtMs = count, .count = count, .scope = playlist, .effectiveFromMs = count, .effectiveToMs = count}};
    };
    MatchRatingAttribution row{.ratingKey = playlist, .segment = segment, .ordinal = ordinal, .coverage = RatingCoverage::Covered};
    if (delta) row.pre = observed(mmr - *delta, ordinal + 49);
    row.post = estimated ? RatingSide{RatingSideState::Estimated, mmr} : observed(mmr, ordinal + 50);
    const auto order = match.ratingMembers.empty() ? 1 : match.ratingMembers.back().order + 1;
    match.ratingMembers.push_back({order, account, guid, playlist, false, std::move(row)});
    match.RecordGraphSlot(account, playlist, guid, opening);
}

inline void SeedGraphFixtureSeries(MatchState& match, const std::string& account, const std::string& playlist,
                                   std::span<const float> values, int opening = 0) {
    for (size_t i = 0; i < values.size(); ++i) {
        const int mmr = static_cast<int>(values[i]);
        const int previous = i > 0 ? static_cast<int>(values[i - 1]) : opening;
        const auto delta = previous > 0 ? std::optional{mmr - previous} : std::nullopt;
        AddGraphFixtureMatch(match, account, playlist, "graph-fixture-" + playlist + "-" + std::to_string(i),
                             mmr, static_cast<int64_t>(i + 1), delta, opening);
    }
}
