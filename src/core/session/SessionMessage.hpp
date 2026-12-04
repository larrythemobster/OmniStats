#pragma once

#include <chrono>
#include <variant>

#include "core/effects/SideEffects.hpp"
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
};

struct ProfileResult {
    MMRRequest request;
    NormalizedProfileResult result;
};

struct RosterFetchFailed {
    std::string playerId;
    uint64_t sessionGeneration;
    uint64_t matchGeneration;
    std::string account;
};

struct SessionMessage {
    using Payload = std::variant<TelemetryEvents::TelemetryEvent, TelemetryDisconnected,
                                 PostMatchResult, ProfileResult, RosterFetchFailed>;

    Payload payload;
    SessionTimestamp postedAt;
};
