#include "network/mmr/MmrStatePublisher.hpp"
#include "network/mmr/MmrTypes.hpp"
#include "core/game/PlaylistMetadata.hpp"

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
        player.rankCounterBuckets = profile.counterBuckets;
        player.rankVerificationSource = profile.rankVerificationSource;
        player.rankReceivedAtMs = profile.receivedAtMs;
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
                                                                     .playlistMmrs = playlists, .playlistMatches = profile.playlistMatches, .counterBuckets = profile.counterBuckets, .source = profile.rankVerificationSource, .receivedAtMs = profile.receivedAtMs});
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
                                                                     .playlistMmrs = profile.playlistMMRs, .playlistMatches = profile.playlistMatches, .counterBuckets = profile.counterBuckets, .source = profile.rankVerificationSource, .receivedAtMs = receivedAtMs});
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
            player.rankCounterBuckets = profile.counterBuckets;
            if (profile.totalWins >= 0) player.totalWins = profile.totalWins;
            player.rankVerificationSource = profile.rankVerificationSource;
            player.rankReceivedAtMs = receivedAtMs;
            player.fetched = true;
            player.fetchFailed = false;
        }
        if (isLocalPlayer && fetchedThisSession) {
            const bool ownerChanged = data.mmrOwnerPrimaryId != req.primaryId;
            bool graphChanged = ownerChanged;
            data.SelectMmrOwner(req.primaryId);
            for (const auto& [playlistName, fetchedMmr] : profile.playlistMMRs) {
                if (fetchedMmr <= 0 || playlistName == "best" || playlistName == "t" ||
                    playlistName == "casual" ||
                    playlistsAwaitingPostMatch.contains(playlistName)) {
                    continue;
                }
                if (req.reason == MMRRequestReason::PostMatch && playlistName == req.playlist) continue;

                const auto gm = match.sessionGamemodes.find(playlistName);
                if (gm != match.sessionGamemodes.end() && gm->second.total > 0) continue;
                auto& history = data.playlists[playlistName];
                if (!history.samples.empty() || history.initialMmr) continue;
                history.initialMmr = fetchedMmr;
                history.samples.push_back(static_cast<float>(fetchedMmr));
                graphChanged = true;
            }
            if (ownerChanged) match.SyncSessionMmrChange();
            if (graphChanged) match.PublishMmrHistory();
        }
    }

    void PublishReconciledPoints(MatchState& match, const ReconcilePublication& pub) {
        const uint64_t currentSessionGeneration = match.sessionGeneration;
        const std::string& myPrimaryId = match.myPrimaryId;
        auto& history = HistoryFor(match, pub.primaryId).playlists[pub.playlist];

        for (const auto& update : pub.updates) {
            if (update.sessionGeneration != currentSessionGeneration) continue;
            const auto& row = update.attribution;
            const auto delta = row.pre.mmr && row.post.mmr ? std::optional{*row.post.mmr - *row.pre.mmr} : std::nullopt;
            history.RecordMatchPoint(SessionMmrPoint{
                                         .matchGuid = update.matchGuid, .mmr = update.mmr, .trackerMatchesPlayed = update.matchesPlayed, .trackerCovered = true, .valueEstimated = update.valueEstimated, .matchDelta = delta, .deltaEstimated = row.pre.state == database::repository::RatingSideState::Estimated || update.valueEstimated, .segment = row.segment, .ordinal = row.ordinal},
                                     update.sessionStartMmr);
        }

        const int seedMmr = pub.currentSessionSeedMmr;
        if (seedMmr > 0 && history.samples.empty() && !history.initialMmr &&
            std::none_of(match.ratingMembers.begin(), match.ratingMembers.end(), [&](const auto& member) {
                return member.account == pub.primaryId && member.key == pub.playlist;
            })) {
            history.initialMmr = seedMmr;
            history.samples.push_back(static_cast<float>(seedMmr));
        }

        if (pub.shouldUpdatePreMatchSnapshots && pub.fetchedMatches >= 0 &&
            match.inMatch && !match.matchFinalized && pub.primaryId == match.myPrimaryId &&
            PlaylistMetadata::MmrKey(match.playlistId) == pub.playlist) {
            for (auto& [snapshotGuid, baseline] : match.preMatchMmrByGuid) {
                if (snapshotGuid != match.matchGuid || pub.protectedSnapshotGuids.count(snapshotGuid)) continue;
                auto matchesIt = baseline.playlistMatches.find(pub.playlist);
                const auto& post = pub.updates.back().attribution.post;
                if (matchesIt == baseline.playlistMatches.end() || !post.evidence ||
                    baseline.source != post.evidence->source ||
                    (matchesIt->second != pub.fetchedMatches && matchesIt->second != pub.fetchedMatches - 1)) continue;
                const auto bucket = baseline.counterBuckets.find(pub.playlist);
                if (bucket == baseline.counterBuckets.end() || std::to_string(bucket->second) != post.evidence->scope) continue;
                matchesIt->second = pub.fetchedMatches;
                baseline.receivedAtMs = post.evidence->receivedAtMs;
                baseline.playlistMmrs[pub.playlist] = *post.mmr;
            }
        }
        if (pub.primaryId == myPrimaryId) match.SyncSessionMmrChange();
        match.PublishMmrHistory();
    }

    void PublishProvisionalPoint(MatchState& match, const ProvisionalPublication& pub) {
        if (pub.sessionGeneration != match.sessionGeneration) return;
        auto& history = HistoryFor(match, pub.primaryId).playlists[pub.playlist];
        if (!history.RecordMatchPoint(SessionMmrPoint{
                                          .matchGuid = pub.matchGuid, .mmr = pub.provisionalMmr, .trackerMatchesPlayed = pub.matchesPlayed, .trackerCovered = false, .valueEstimated = true, .outcomePending = pub.outcomePending},
                                      pub.sessionStartMmr)) return;
        if (pub.primaryId == match.myPrimaryId) match.SyncSessionMmrChange();
        match.PublishMmrHistory();
    }

} // namespace MmrPublisher
