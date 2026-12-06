#pragma once

#include "database/repository/MatchRatingAttributions.hpp"

#include <map>
#include <span>
#include <string_view>

namespace SessionRating {
    using database::repository::MatchRatingAttribution;

    struct Member {
        int64_t order = 0;
        std::string account;
        std::string guid;
        std::string key;
        bool outcomePending = false;
        std::optional<MatchRatingAttribution> attribution;
    };

    enum class Status { Complete,
                        Partial,
                        Unknown,
                        NoRatedMatches };

    struct Change {
        Status status = Status::NoRatedMatches;
        std::optional<int> value;
        int verified = 0;
        int expected = 0;

        bool operator==(const Change&) const = default;
    };

    struct Totals {
        Change ranked;
        std::map<std::string, Change> byKey;

        bool operator==(const Totals&) const = default;
    };

    // Members are in capture order; missing attributions retain their slot.
    Totals Fold(std::span<const Member> members, std::string_view account, bool ended);
}
