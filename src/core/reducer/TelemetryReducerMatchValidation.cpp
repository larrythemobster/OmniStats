#include "core/reducer/TelemetryReducer.hpp"

#include <algorithm>
#include <iostream>
#include <utility>

#include "core/game/PlaylistMetadata.hpp"
#include "core/reducer/TelemetryReducerDetail.hpp"

using namespace TelemetryReducerDetail;

CapturedMatch TelemetryReducer::CaptureMatch(const MatchState& state) {
    CapturedMatch match;
    match.arenaName = state.arenaName;
    match.matchGuid = state.matchGuid;
    match.playlistId = state.playlistId;
    match.matchGeneration = state.activeMatchGeneration;
    match.sessionGeneration = state.sessionGeneration;
    match.myPrimaryId = state.myPrimaryId;
    match.myTeam = state.myTeam;
    if (!state.ratingRun.empty()) {
        match.ratingCapture = MatchRatingCapture{
            state.RatingGeneration(match.myPrimaryId),
            static_cast<int64_t>(match.matchGeneration)};
    }
    match.score = state.score;
    match.roundEverStarted = state.roundEverStarted;
    match.localPlayerWasActive = state.localPlayerWasActive;
    match.localPlayerWasSpectator = state.localPlayerWasSpectator;
    match.localPlayerDisappeared =
        state.localPlayerPresenceObserved && !state.localPlayerPresentInLatestUpdate;
    match.finishedBeforeExit = state.score[0] != state.score[1] &&
                               (state.overtimeStartedAtMs || (state.regulationClockStart && state.regulationClockLatest <= 0.0f));
    match.explicitLocalForfeit = state.explicitLocalForfeit;
    match.nonLiveReplay = state.nonLiveReplayActive;
    match.stats = state.currentMatch;
    match.events = state.matchEvents;

    if (MatchAnalytics analytics = state.analytics.Snapshot(); !analytics.Empty()) match.analytics = std::move(analytics);

    match.roster = state.departedRoster;
    for (const auto& [primaryId, player] : state.roster) {
        match.roster[primaryId] = player;
    }
    match.mode = PlaylistMetadata::CanonicalMode(match.playlistId);
    if (match.mode.empty()) match.mode = "unknown";

    const auto snapshotIt = state.preMatchMmrByGuid.find(state.matchGuid);
    if (snapshotIt != state.preMatchMmrByGuid.end()) {
        match.preMatchMmr = snapshotIt->second;
        match.hasPreMatchMmr = true;
    }

    const int64_t nowMs = state.currentReducerNowMs;
    if (state.overtimeStartedAtMs.has_value()) {
        const float rawOt = static_cast<float>(nowMs - *state.overtimeStartedAtMs) / 1000.0f;
        const float pausedOt = state.PausedSecondsWithin(*state.overtimeStartedAtMs, nowMs);
        match.overtimeSeconds = (std::max)(0.0f, rawOt - pausedOt);
    } else {
        match.overtimeSeconds = 0.0f;
    }

    const float regulationSeconds =
        state.regulationClockStart.has_value()
            ? (std::max)(0.0f, *state.regulationClockStart - state.regulationClockLatest)
            : 0.0f;
    match.durationSeconds = regulationSeconds > 0.0f ? regulationSeconds + match.overtimeSeconds : 0.0f;
    match.endedAtUnixMs = state.currentReducerNowUnixMs;
    return match;
}

TelemetryReducer::MatchEndDecision TelemetryReducer::ClassifyMatchEnd(
    const CapturedMatch& match,
    int winnerTeam) {
    MatchEndDecision decision;

    if (match.nonLiveReplay) {
        decision.voidReason = "non_live_replay";
        return decision;
    }

    if (!PlaylistMetadata::HasAuthoritativeId(match.playlistId)) {
        decision.voidReason = "missing_playlist_id";
        return decision;
    }

    if (const char* reason = PlaylistMetadata::NonRecordableReason(match.playlistId)) {
        decision.voidReason = reason;
        return decision;
    }

    if (winnerTeam != 0 && winnerTeam != 1) {
        decision.voidReason = "invalid_winner";
        return decision;
    }

    if (match.myTeam != 0 && match.myTeam != 1) {
        decision.voidReason = match.localPlayerWasSpectator
                                  ? "local_player_spectator_bug"
                                  : "local_player_team_unknown";
        return decision;
    }

    if (!match.roundEverStarted) {
        decision.voidReason = "round_never_started";
        return decision;
    }

    if (!match.localPlayerWasActive) {
        decision.voidReason = match.localPlayerWasSpectator
                                  ? "local_player_spectator_bug"
                                  : "local_player_never_active";
        return decision;
    }

    decision.shouldCount = true;
    decision.shouldPersist = true;
    decision.iWon = (winnerTeam == match.myTeam);
    decision.resultText = decision.iWon ? "Win" : "Loss";
    return decision;
}

bool TelemetryReducer::IsValidEarlyCompetitiveExit(
    const MatchState& state,
    std::string& voidReason) {
    if (!state.inMatch) {
        voidReason = "match_not_active";
        return false;
    }
    if (state.matchFinalized) {
        voidReason = "match_already_finalized";
        return false;
    }
    if (state.nonLiveReplayActive) {
        voidReason = "non_live_replay";
        return false;
    }
    if (!PlaylistMetadata::HasAuthoritativeId(state.playlistId)) {
        voidReason = "missing_playlist_id";
        return false;
    }
    if (state.localPlayerWasSpectator) {
        voidReason = "local_player_spectator_bug";
        return false;
    }
    if (!state.roundEverStarted) {
        voidReason = "round_never_started";
        return false;
    }
    if (!state.localPlayerWasActive) {
        voidReason = "local_player_never_active";
        return false;
    }
    if (state.myTeam != 0 && state.myTeam != 1) {
        voidReason = "local_player_team_unknown";
        return false;
    }
    if (state.matchGuid.empty()) {
        voidReason = "missing_match_guid";
        return false;
    }
    if (const char* reason = PlaylistMetadata::NonRecordableReason(state.playlistId)) {
        voidReason = reason;
        return false;
    }
    if (!PlaylistMetadata::IsRanked(state.playlistId)) {
        voidReason = PlaylistMetadata::IsCasual(state.playlistId) ? "casual_playlist" : "untracked_or_non_competitive_playlist";
        return false;
    }

    return true;
}

namespace TelemetryReducerDetail {

    bool BuildPostMatchMmrRefresh(const CapturedMatch& match, bool won, PostMatchMmrRefresh& refresh) {
        if (match.matchGuid.empty() || match.myPrimaryId.empty()) return false;
        const std::string mmrKey = PlaylistMetadata::MmrKey(match.playlistId);
        if (mmrKey.empty()) return false;

        const auto playerIt = match.roster.find(match.myPrimaryId);
        if (playerIt == match.roster.end()) return false;
        const auto& player = playerIt->second;

        int previousMmr = player.mmr;
        int previousMatches = -1;
        bool previousMmrIsPlaylistSpecific = false;
        bool usedCapturedSnapshot = false;
        RankCounterScope scope;
        int64_t receivedAtMs = 0;
        if (match.hasPreMatchMmr) {
            const auto mmrIt = match.preMatchMmr.playlistMmrs.find(mmrKey);
            if (mmrIt != match.preMatchMmr.playlistMmrs.end() && mmrIt->second > 0) {
                previousMmr = mmrIt->second;
                previousMmrIsPlaylistSpecific = true;
                usedCapturedSnapshot = true;
                const auto countIt = match.preMatchMmr.playlistMatches.find(mmrKey);
                if (countIt != match.preMatchMmr.playlistMatches.end()) {
                    previousMatches = countIt->second;
                    receivedAtMs = match.preMatchMmr.receivedAtMs;
                    const auto bucket = match.preMatchMmr.counterBuckets.find(mmrKey);
                    if (bucket != match.preMatchMmr.counterBuckets.end()) scope = {match.preMatchMmr.source, bucket->second};
                }
            }
        }

        if (!usedCapturedSnapshot) {
            const auto plIt = player.playlists.find(mmrKey);
            if (plIt != player.playlists.end() && plIt->second > 0) {
                previousMmr = plIt->second;
                previousMmrIsPlaylistSpecific = true;
            }
            const auto countIt = player.playlistMatches.find(mmrKey);
            if (countIt != player.playlistMatches.end()) {
                previousMatches = countIt->second;
                receivedAtMs = player.rankReceivedAtMs;
                const auto bucket = player.rankCounterBuckets.find(mmrKey);
                if (bucket != player.rankCounterBuckets.end()) scope = {player.rankVerificationSource, bucket->second};
            }
        }

        refresh = PostMatchMmrRefresh{
            .primaryId = match.myPrimaryId,
            .name = player.name,
            .matchGuid = match.matchGuid,
            .playlist = mmrKey,
            .previousMmr = previousMmr,
            .previousMatches = previousMatches,
            .previousMmrIsPlaylistSpecific = previousMmrIsPlaylistSpecific,
            .won = won,
            .counterScope = std::move(scope),
            .previousRankAtMs = receivedAtMs,
            .endedAtUnixMs = match.endedAtUnixMs};
        return true;
    }

} // namespace TelemetryReducerDetail
