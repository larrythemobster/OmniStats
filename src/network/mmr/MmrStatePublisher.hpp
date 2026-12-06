#pragma once

#include "core/state/MatchState.hpp"
#include <map>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

struct MMRRequest;
struct NormalizedProfileResult;

namespace MmrPublisher {

    struct ReconciledMatchUpdate {
        std::string matchGuid;
        int mmr = 0;
        int matchesPlayed = -1;
        int sessionStartMmr = 0;
        bool won = false;
        bool provisional = false;
        bool valueEstimated = false;
        bool inSession = true;
        uint64_t sessionGeneration = 0;
        database::repository::MatchRatingAttribution attribution;
    };

    struct ReconcilePublication {
        std::string primaryId;
        std::string playlist;
        uint64_t sessionGeneration = 0;
        std::vector<ReconciledMatchUpdate> updates;
        bool hasRecapUpdate = false;
        int recapLatestMmr = 0;
        int currentSessionSeedMmr = 0;
        bool shouldUpdatePreMatchSnapshots = false;
        int fetchedMatches = -1;
        std::unordered_set<std::string> protectedSnapshotGuids;
        std::unordered_set<uint64_t> pendingSessionGenerations;
    };

    struct ProvisionalPublication {
        std::string primaryId;
        std::string playlist;
        std::string matchGuid;
        uint64_t sessionGeneration = 0;
        int provisionalMmr = 0;
        int sessionStartMmr = 0;
        int matchesPlayed = -1;
        bool won = false;
        bool replaceExisting = false;
    };

    bool PublishCachedLocalRoster(MatchState& match, const std::string& primaryId, uint64_t sessionGeneration,
                                  const NormalizedProfileResult& profile);

    void PublishProfileResult(MatchState& match, const MMRRequest& req, const NormalizedProfileResult& profile,
                              int64_t receivedAtMs, const std::unordered_set<std::string>& playlistsAwaitingPostMatch = {});

    void PublishReconciledPoints(MatchState& match, const ReconcilePublication& pub);
    void PublishProvisionalPoint(MatchState& match, const ProvisionalPublication& pub);

} // namespace MmrPublisher
