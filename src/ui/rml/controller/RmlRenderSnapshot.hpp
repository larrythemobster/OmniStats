#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/state/SessionState.hpp"
#include "core/state/LiveMatchSnapshot.hpp"
#include "database/HistoryReadTypes.hpp"
#include "database/ReadModel.hpp"
#include "database/StatsReadTypes.hpp"

struct RmlRenderSnapshot {
    std::shared_ptr<const LiveMatchSnapshot> live = std::make_shared<const LiveMatchSnapshot>();
    bool accountSignedIn = false;
    std::string myPrimaryId;
    database::ReadSnapshot<AccountStats> accountStats;
    database::ReadSnapshot<DetailedStatsSummary> detailedStatsSummary;

    struct PlaylistGraph {
        std::vector<float> samples;
        std::vector<bool> estimated;
        float baseline = -1.0f;
    };
    std::map<std::string, PlaylistGraph> playlistGraphs;
    database::ReadSnapshot<LifetimeMmrSeries> lifetimeMmr;
    uint64_t recentMatchesRevision = 0;
    std::vector<SessionMatchSummary> recentSavedMatches;
    bool recentSavedMatchesLoaded = false;
    bool showLifetimeGraph = false;
    std::string graphAccount;
    std::string graphAccountLabel;

    // Identity key -> single-line preview, refreshed when SessionState::notes changes.
    std::unordered_map<std::string, std::string> notePreviews;
    std::unordered_map<std::string, std::vector<std::string>> noteTags;
    bool notesLoaded = false;
    uint64_t notesVersion = 0;
};
