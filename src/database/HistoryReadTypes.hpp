#pragma once

#include "core/state/SessionTypes.hpp"
#include <optional>
#include <string_view>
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

struct RecentMatchesKey {
    struct View {
        std::string_view account;
        int limit;
    };

    explicit RecentMatchesKey(View key) : account(key.account), limit(key.limit) {}

    bool operator==(const RecentMatchesKey&) const = default;
    bool operator==(View key) const {
        return account == key.account && limit == key.limit;
    }
    bool operator==(std::string_view player) const {
        return account == player;
    }

    std::string account;
    int limit;
};

struct LifetimeMmrKey {
    struct View {
        std::string_view account;
        std::string_view playlist;
    };

    explicit LifetimeMmrKey(View key) : account(key.account), playlist(key.playlist) {}

    bool operator==(const LifetimeMmrKey&) const = default;
    bool operator==(View key) const {
        return account == key.account && playlist == key.playlist;
    }
    bool operator==(std::string_view player) const {
        return account == player;
    }

    std::string account;
    std::string playlist;
};

struct LifetimeMmrDelta {
    std::optional<int> value;
    HistoryRatingStatus status = HistoryRatingStatus::Unknown;
};

inline constexpr int kVisibleLifetimeGraphMatches = 25;

struct LifetimeMmrRecord {
    int64_t matchId = 0;
    std::string guid;
    std::string key;
    int64_t endedAtUnixMs = 0;
    bool pending = false;
    std::optional<int> post;
    HistoryRatingStatus status = HistoryRatingStatus::Unknown;
    bool legacyEstimated = false;
    bool legacyPending = false;
    LifetimeMmrDelta delta;
    std::optional<database::repository::MatchRatingAttribution> rating;
};

struct LifetimeMmrSeries {
    std::vector<LifetimeMmrRecord> records;
    std::vector<int64_t> timestamps;
    std::vector<float> ratings;
    std::vector<bool> estimated;
    std::vector<LifetimeMmrDelta> deltas;
    std::vector<HistoryRatingStatus> statuses;
    std::vector<bool> breakBefore;
    std::vector<bool> legacy;
};
