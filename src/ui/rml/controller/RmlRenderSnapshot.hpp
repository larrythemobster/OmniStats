#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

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

    std::shared_ptr<const SessionGraph> sessionGraph;
    database::ReadSnapshot<LifetimeMmrSeries> lifetimeMmr;
    uint64_t recentMatchesRevision = 0;
    std::vector<SessionMatchSummary> recentSavedMatches;
    bool recentSavedMatchesLoaded = false;
    bool showLifetimeGraph = false;
    std::string graphAccount;
    std::string graphAccountLabel;
    uint64_t graphAccountsRevision = 0;

    std::unordered_map<std::string, std::string> notePreviews;
    std::unordered_map<std::string, std::vector<std::string>> noteTags;
    bool notesLoaded = false;
    uint64_t notesVersion = 0;
};
