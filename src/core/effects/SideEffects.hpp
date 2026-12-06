#pragma once
#include <string>
#include <optional>
#include <vector>
#include <array>
#include <cstdint>
#include "core/state/MatchSaveSnapshot.hpp"
#include "core/state/DiscordPresenceSnapshot.hpp"
#include "network/mmr/MmrTypes.hpp"

struct PostMatchMmrRefresh {
    std::string primaryId;
    std::string name;
    std::string matchGuid;
    std::string playlist;
    int previousMmr = 0;
    int previousMatches = -1;
    bool previousMmrIsPlaylistSpecific = false;
    bool won = false;
    bool provisionalImmediately = false;
    RankCounterScope counterScope;
    int64_t previousRankAtMs = 0;
    int64_t endedAtUnixMs = 0;
};

struct PendingDestroyedMatchMmrRefresh {
    std::string primaryId;
    std::string name;
    std::string matchGuid;
    std::string playlist;
    int localTeam = -1;
    std::array<int, 2> score{};
    int previousMmr = 0;
    int previousMatches = -1;
    bool previousMmrIsPlaylistSpecific = false;
    bool localPlayerDisappeared = false;
    bool explicitLocalForfeit = false;
    int64_t destroyedAtUnixMs = 0;
    bool validCompetitiveMatch = false;
    RankCounterScope counterScope;
    int64_t previousRankAtMs = 0;
};

struct ResolvedDestroyedMatch {
    std::string matchGuid;
    bool won = false;
    std::string account;
    int64_t endedAtUnixMs = 0;
};

struct DestroyedMatchConfirmed {
    std::string matchGuid;
    bool won = false;
};

struct RetryPostMatch {
    MMRRequest request;
    std::chrono::milliseconds delay;
};

struct ConfirmedLocalAccount {
    std::string primaryId;
    std::string name;
};

struct SideEffects {
    bool pushDiscord = false;
    DiscordPresenceSnapshot discordSnapshot;
    std::vector<std::pair<std::string, std::string>> fetchMmrQueue;
    std::optional<PostMatchMmrRefresh> postMatchMmrRefresh;
    std::optional<PendingDestroyedMatchMmrRefresh> pendingDestroyedMatch;
    std::optional<MMRRequest> fetchPostMatch;
    std::optional<RetryPostMatch> retryPostMatch;
    std::optional<SessionMatchSummary> pendingMatchHistory;
    std::optional<ResolvedDestroyedMatch> resolvedDestroyedMatch;
    std::vector<std::string> fetchEncounterQueue;
    bool saveMatch = false;
    MatchSaveSnapshot saveSnapshot;
    std::vector<MatchSaveSnapshot> additionalMatchSaves;
    std::optional<MatchSaveSnapshot> provisionalSaveSnapshot;
    std::optional<SessionRecap> persistSession;
    std::vector<std::vector<MatchRatingWrite>> ratingSpans;
    // Unix time at which a new match lifecycle started; closes the session if it went inactive.
    std::optional<int64_t> closeSessionIfInactiveAtUnix;
    std::optional<SessionRecap> updateSession;
    std::optional<ConfirmedLocalAccount> confirmedLocalAccount;
    // Identity changes: the saved local id (empty clears it) and the account whose MMR history is shown.
    std::optional<std::string> persistLocalPrimaryId;
    bool clearKnownPrimaryIds = false;
    std::optional<std::string> selectMmrOwner;
};
