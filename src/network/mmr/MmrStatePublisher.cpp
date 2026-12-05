#include "network/mmr/MmrStatePublisher.hpp"
#include "network/mmr/MmrTypes.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace MmrPublisher {

    namespace {

        AccountMmrHistory& HistoryFor(MatchState& match, const std::string& account) {
            auto& history = match.mmrHistory;
            if (match.myPrimaryId.empty() || history.mmrOwnerPrimaryId.empty()) {
                history.SelectMmrOwner(match.myPrimaryId.empty() ? account : match.myPrimaryId);
            }
            return history.mmrOwnerPrimaryId == account ? history : history.inactiveMmrHistories[account];
        }

    } // namespace

    bool PublishCachedLocalRoster(MatchState& match, const std::string& primaryId, uint64_t sessionGeneration,
                                  const NormalizedProfileResult& profile) {
        if (match.myPrimaryId != primaryId || match.sessionGeneration != sessionGeneration) return false;
        const auto playerIt = match.roster.find(primaryId);
        if (playerIt == match.roster.end()) return false;
        auto& player = playerIt->second;
        const auto& playlists = profile.playlistMMRs;
        player.playlists = playlists;
        player.playlistTiers = profile.playlistTiers;
        player.playlistMatches = profile.playlistMatches;
        player.rankReceivedAtMs = 0;
        player.mmr = profile.bestMmr;
        player.rankTier = profile.bestTier;
        if (profile.totalWins >= 0) player.totalWins = profile.totalWins;
        player.fetched = true;
        player.fetchFailed = false;
        if (match.inMatch && !match.matchGuid.empty() && !match.preMatchMmrByGuid.count(match.matchGuid)) {
            const bool hasPlaylistMmr = std::any_of(playlists.begin(), playlists.end(),
                                                    [](const auto& entry) { return entry.first != "best" && entry.second > 0; });
            if (hasPlaylistMmr) {
                match.preMatchMmrByGuid.emplace(match.matchGuid, LocalPreMatchMmrSnapshot{
                                                                     .playlistMmrs = playlists, .playlistMatches = profile.playlistMatches});
            }
        }
        return true;
    }

    void PublishProfileResult(MatchState& match, const MMRRequest& req, const NormalizedProfileResult& profile,
                              int64_t receivedAtMs, const std::unordered_set<std::string>& playlistsAwaitingPostMatch) {
        auto& data = match.mmrHistory;
        const bool fetchedThisSession = req.sessionGeneration == match.sessionGeneration;
        const bool isLocalPlayer = req.primaryId == match.myPrimaryId;
        if (req.reason == MMRRequestReason::Roster && fetchedThisSession &&
            req.primaryId == match.myPrimaryId && match.inMatch && !match.matchGuid.empty() &&
            !match.preMatchMmrByGuid.count(match.matchGuid)) {
            const bool hasPlaylistMmr = std::any_of(profile.playlistMMRs.begin(), profile.playlistMMRs.end(),
                                                    [](const auto& entry) { return entry.first != "best" && entry.second > 0; });
            if (hasPlaylistMmr) {
                match.preMatchMmrByGuid.emplace(match.matchGuid, LocalPreMatchMmrSnapshot{
                                                                     .playlistMmrs = profile.playlistMMRs, .playlistMatches = profile.playlistMatches});
            }
        }
        auto rosterIt = match.roster.find(req.primaryId);
        if (rosterIt == match.roster.end() && isLocalPlayer) {
            rosterIt = match.roster.try_emplace(req.primaryId).first;
        }
        if (rosterIt != match.roster.end() && (isLocalPlayer || fetchedThisSession)) {
            auto& player = rosterIt->second;
            player.primaryId = req.primaryId;
            if (player.name.empty()) player.name = req.name;
            player.mmr = profile.bestMmr;
            player.rankTier = profile.bestTier;
            player.playlists = profile.playlistMMRs;
            player.playlistTiers = profile.playlistTiers;
            player.playlistMatches = profile.playlistMatches;
            if (profile.totalWins >= 0) player.totalWins = profile.totalWins;
            player.rankVerificationSource = profile.rankVerificationSource;
            player.rankReceivedAtMs = receivedAtMs;
            player.fetched = true;
            player.fetchFailed = false;
        }
        if (isLocalPlayer && fetchedThisSession) {
            data.SelectMmrOwner(req.primaryId);
            for (const auto& [playlistName, fetchedMmr] : profile.playlistMMRs) {
                if (fetchedMmr <= 0 || playlistName == "best" || playlistName == "t" ||
                    playlistName == "casual" ||
                    playlistsAwaitingPostMatch.contains(playlistName)) {
                    continue;
                }
                if (req.reason == MMRRequestReason::PostMatch && playlistName == req.playlist) continue;

                auto& playlistHistory = data.playlists[playlistName];
                if (playlistHistory.samples.empty() && !playlistHistory.initialMmr) {
                    const auto gmIt = match.sessionGamemodes.find(playlistName);
                    const bool matchesPlayedInPlaylist = gmIt != match.sessionGamemodes.end() && gmIt->second.total > 0;
                    if (!matchesPlayedInPlaylist) {
                        playlistHistory.initialMmr = fetchedMmr;
                    }
                }
                if (playlistHistory.samples.empty() || static_cast<int>(std::lround(playlistHistory.samples.back())) != fetchedMmr) {
                    playlistHistory.samples.push_back(static_cast<float>(fetchedMmr));
                }
            }
            match.SyncSessionMmrChange();
            match.PublishMmrHistory();
        }
    }

    std::optional<SessionRecap> PublishReconciledPoints(MatchState& match, const ReconcilePublication& pub) {
        std::optional<SessionRecap> updatedRecap;
        const uint64_t currentSessionGeneration = match.sessionGeneration;
        const std::string& myPrimaryId = match.myPrimaryId;
        auto& history = HistoryFor(match, pub.primaryId).playlists[pub.playlist];

        for (const auto& update : pub.updates) {
            if (update.sessionGeneration != currentSessionGeneration) continue;
            history.RecordMatchPoint(SessionMmrPoint{.matchGuid = update.matchGuid, .mmr = update.mmr, .trackerMatchesPlayed = update.matchesPlayed, .trackerCovered = true, .valueEstimated = update.valueEstimated}, update.sessionStartMmr);
        }

        int seedMmr = pub.currentSessionSeedMmr;
        if (pub.sessionGeneration != currentSessionGeneration) {
            seedMmr = 0;
            const bool pendingPreviousSession = std::any_of(
                pub.pendingSessionGenerations.begin(), pub.pendingSessionGenerations.end(),
                [&](uint64_t generation) { return generation != currentSessionGeneration; });
            if (!pendingPreviousSession && !pub.updates.empty() &&
                pub.updates.back().sessionGeneration != currentSessionGeneration) {
                seedMmr = pub.updates.back().mmr;
            }
        }
        if (seedMmr > 0 && history.samples.empty() && !history.initialMmr) {
            history.initialMmr = seedMmr;
            history.samples.push_back(static_cast<float>(seedMmr));
        }

        auto recap = match.lastSessionRecap;
        if (recap.valid && recap.sessionGeneration != currentSessionGeneration &&
            recap.mmrOwnerPrimaryId == pub.primaryId &&
            pub.pendingSessionGenerations.count(recap.sessionGeneration) == 0) {
            int recapLatestMmr = 0;
            for (const auto& update : pub.updates) {
                if (update.sessionGeneration == recap.sessionGeneration) {
                    recapLatestMmr = update.mmr;
                }
            }
            const auto recapInitialIt = recap.playlistInitialMmr.find(pub.playlist);
            if (recapLatestMmr > 0 &&
                recapInitialIt != recap.playlistInitialMmr.end() && recapInitialIt->second > 0) {
                recap.totals.mmrChangeByPlaylist[pub.playlist] = recapLatestMmr - recapInitialIt->second;
                recap.totals.totalMmrChange = static_cast<float>(
                    CalculateTrackedSessionMmrChange(recap.totals.mmrChangeByPlaylist));
                updatedRecap = recap;
                match.lastSessionRecap = recap;
            }
        }

        if (pub.shouldUpdatePreMatchSnapshots && pub.fetchedMatches >= 0 &&
            match.inMatch && !match.matchFinalized && pub.primaryId == match.myPrimaryId) {
            for (auto& [snapshotGuid, baseline] : match.preMatchMmrByGuid) {
                if (pub.protectedSnapshotGuids.count(snapshotGuid)) continue;
                auto matchesIt = baseline.playlistMatches.find(pub.playlist);
                if (matchesIt == baseline.playlistMatches.end() || matchesIt->second < 0 ||
                    matchesIt->second >= pub.fetchedMatches) continue;
                matchesIt->second = pub.fetchedMatches;
                baseline.playlistMmrs[pub.playlist] = pub.updates.empty() ? 0 : pub.updates.back().mmr;
            }
        }
        if (pub.primaryId == myPrimaryId) match.SyncSessionMmrChange();
        match.PublishMmrHistory();
        return updatedRecap;
    }

    void PublishProvisionalPoint(MatchState& match, const ProvisionalPublication& pub) {
        if (pub.sessionGeneration != match.sessionGeneration) return;
        auto& history = HistoryFor(match, pub.primaryId).playlists[pub.playlist];
        if (!history.RecordMatchPoint(SessionMmrPoint{.matchGuid = pub.matchGuid, .mmr = pub.provisionalMmr, .trackerMatchesPlayed = pub.matchesPlayed, .trackerCovered = false, .valueEstimated = true}, pub.sessionStartMmr)) return;
        if (pub.primaryId == match.myPrimaryId) match.SyncSessionMmrChange();
        match.PublishMmrHistory();
    }

} // namespace MmrPublisher
