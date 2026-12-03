#pragma once

#include "core/game/Insights.hpp"
#include "core/game/MatchAnalytics.hpp"
#include "core/state/SessionTypes.hpp"

#include <string>
#include <string_view>
#include <vector>

struct InsightsKey {
    explicit InsightsKey(std::string_view id) : account(id) {}

    bool operator==(const InsightsKey&) const = default;
    bool operator==(std::string_view id) const {
        return account == id;
    }

    std::string account;
};

struct InsightsHistory {
    std::vector<PersonRecord> people;
    std::vector<MatchOutcome> outcomes;
    std::vector<MatchMmrContext> mmrContext;
    std::vector<SessionRecap> sessions;
    std::vector<AnalyticsMatchRow> analyticsMatches;
};
