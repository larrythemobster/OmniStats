#pragma once

#include <chrono>
#include <future>
#include <memory>
#include <variant>
#include <vector>

#include "core/effects/SideEffects.hpp"
#include "database/DatabaseTypes.hpp"
#include "network/telemetry/TelemetryEvents.hpp"

struct SessionTimestamp {
    std::chrono::steady_clock::time_point steady;
    std::chrono::system_clock::time_point wall;

    static SessionTimestamp Now() {
        return {std::chrono::steady_clock::now(), std::chrono::system_clock::now()};
    }
};

struct TelemetryDisconnected {
    bool rlRunning = true;
};

struct PostMatchResult {
    MMRRequest request;
    int fetchedMmr = 0;
    int fetchedMatches = -1;
    std::optional<NormalizedProfileResult> profile;
    RankCounterScope counterScope;
};

struct ProfileResult {
    MMRRequest request;
    NormalizedProfileResult result;
};

struct RosterFetchFailed {
    std::string playerId;
    uint64_t matchGeneration;
    std::string account;
};

struct EncounterRecord {
    std::string account;
    std::string playerId;
    PersonRecord record;
    uint64_t matchGeneration;
};

struct SelectIdentity {
    std::string primaryId;
};

struct LocalHistoryReview;
struct ClearLocalIdentity {
    std::shared_ptr<std::promise<std::string>> completion;
    std::shared_ptr<const LocalHistoryReview> reviewed;
};

struct ResetSession {};

// The user settled a pending match; the database already holds the result.
struct MatchResultChosen {
    std::string matchGuid;
    bool won = false;
};

struct RecoveredMatchRatings {
    std::vector<MatchRatingWrite> writes;
};

struct SessionMessage {
    using Payload = std::variant<TelemetryEvents::TelemetryEvent, TelemetryDisconnected,
                                 PostMatchResult, ProfileResult, RosterFetchFailed, EncounterRecord,
                                 SelectIdentity, ClearLocalIdentity, ResetSession, MatchResultChosen, RecoveredMatchRatings>;

    Payload payload;
    SessionTimestamp postedAt;
};
