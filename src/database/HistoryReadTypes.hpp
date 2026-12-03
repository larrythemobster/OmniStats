#pragma once

#include "core/state/SessionTypes.hpp"
#include <variant>

struct MatchPageKey {
    MatchQuery query;
    bool operator==(const MatchPageKey&) const = default;
};

struct MatchPage {
    std::vector<MatchRow> rows;
    int total = 0;
};

struct MatchDetailKey {
    std::variant<int64_t, std::string> match;
    std::string account;
    bool operator==(const MatchDetailKey&) const = default;
};
