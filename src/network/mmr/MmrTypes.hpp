#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>
#include <array>
#include <nlohmann/json_fwd.hpp>
#include "core/game/RankProgress.hpp"

enum class MMRRequestReason {
    Roster,
    PostMatch,
    TrackedAccount
};

struct MMRRequest {
    std::string primaryId;
    std::string name;
    MMRRequestReason reason = MMRRequestReason::Roster;
    std::string matchGuid;
    std::string playlist;
    int previousMmr = 0;
    int previousMatches = -1;
    bool previousMmrIsPlaylistSpecific = false;
    bool won = false;
    bool resultKnown = true;
    int retriesRemaining = 2;
    std::chrono::steady_clock::time_point notBefore{};
    // Original session for post-match requests; dispatch session for roster requests.
    uint64_t sessionGeneration = 0;
    uint64_t trackedGeneration = 0;
    uint64_t dispatchSessionGeneration = 0;
    uint64_t matchGeneration = 0;
    std::string localAccount;
    uint64_t historyEpoch = 0;
    std::optional<int64_t> previousServerObservationMs;
};

struct MMRProfileTotals {
    int totalWins = -1;
};

enum class CustomApiFetchResult {
    SuccessFinished,
    AuthFailure,
    Maintenance,
    RateLimited,
    TransientError,
    UnusableData,
    DisabledOrNotReady
};

struct SeasonRewards {
    int level = 0;
    int wins = 0;
};

struct RankCounterScope {
    std::string source;
    int bucket = -1;

    explicit operator bool() const {
        return !source.empty() && bucket >= 0;
    }
    bool operator==(const RankCounterScope&) const = default;
};

struct NormalizedProfileResult {
    int bestMmr = 0;
    std::string bestTier = "Unranked";
    std::string bestPlaylistName = "best";
    std::map<std::string, int> playlistMMRs;
    std::map<std::string, std::string> playlistTiers;
    std::map<std::string, int> playlistMatches;
    std::map<std::string, int> playlistStreaks;
    int totalWins = -1;
    std::string rankVerificationSource = "Tracker";
    std::string displayName;
    std::optional<SeasonRewards> seasonRewards;
    std::map<std::string, int> counterBuckets;
    int64_t receivedAtMs = 0;
    // ServerA omits this field on older versions. A malformed field is -1, not an omission.
    int64_t observedAtUnixMs = 0;

    bool UsesServerReceipt() const {
        return rankVerificationSource == "ServerA" && observedAtUnixMs == 0;
    }

    int64_t EvidenceTimeMs() const {
        if (rankVerificationSource != "ServerA") return receivedAtMs;
        if (observedAtUnixMs < 0 || (receivedAtMs > 0 && observedAtUnixMs > receivedAtMs)) return 0;
        if (observedAtUnixMs > 0) return observedAtUnixMs;
        // A receipt can date a scoped match count, but cannot prove the server refreshed its cache.
        for (const auto& [key, bucket] : counterBuckets) {
            if (bucket < 0) continue;
            const auto count = playlistMatches.find(key);
            if (count != playlistMatches.end() && count->second >= 0) return receivedAtMs;
        }
        return 0;
    }

    RankCounterScope CounterScope(const std::string& key) const {
        const auto it = counterBuckets.find(key);
        if (it == counterBuckets.end() || it->second < 0) return {};
        return {rankVerificationSource, it->second};
    }
};

enum class TrackedAccountFetchStatus {
    Fetching,
    Retrying,
    RateLimited,
    Success,
    NotFound,
    NoRankedData,
    AuthRequired,
    ProviderUnavailable,
    Unsupported,
    Failed
};

struct TrackedAccountFetchEvent {
    std::string primaryId;
    uint64_t trackedGeneration = 0;
    TrackedAccountFetchStatus status = TrackedAccountFetchStatus::Failed;
    NormalizedProfileResult profile;
    std::chrono::system_clock::time_point retryAt{};
    std::string detail;
};

enum class TrackedEnqueueResult {
    Queued,
    AlreadyQueued,
    ProviderUnavailable,
    InvalidIdentity
};
