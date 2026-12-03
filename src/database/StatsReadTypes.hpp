#pragma once

#include "core/state/SessionTypes.hpp"

#include <map>
#include <string>
#include <string_view>

struct AccountStatsKey {
    explicit AccountStatsKey(std::string_view id) : account(id) {}

    bool operator==(const AccountStatsKey&) const = default;
    bool operator==(std::string_view id) const {
        return account == id;
    }

    std::string account;
};

struct DetailedStatsSummaryKey {
    bool operator==(const DetailedStatsSummaryKey&) const = default;
};

struct AccountStats {
    int currentWins = 0;
    int currentLosses = 0;
    int longestWins = 0;
    int longestLosses = 0;
    std::map<std::string, GamemodeStat> gamemodes;
};

struct DetailedStatsSummary {
    int matchCount = 0;
    std::string sinceDate;
};
