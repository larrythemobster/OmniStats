#include "core/state/MatchState.hpp"

#include "core/game/Insights.hpp"
#include "core/game/RankProgress.hpp"

#include <algorithm>
#include <cmath>

void MatchState::ResetMatch(const std::string& newArena, const std::string& newArenaAsset) {
    static_cast<ActiveMatchState&>(*this) = {};
    departedRoster.clear();
    inMatch = true;
    arenaName = newArena;
    arenaAsset = newArenaAsset;
    lastMatchWasVoid = false;
    lastMatchVoidReason.clear();
    matchSummaryScore = {0, 0};
    matchSummaryMyTeam = -1;
    matchSummaryWinnerTeam = -1;
    matchSummaryOvertimeSeconds = 0.0f;
    static_cast<MatchTimeline&>(*this) = {};
    ++hideOverlaySequence;
}

void MatchState::PublishMmrHistory() {
    ++mmrHistory.version;
    sessionMmr = std::make_shared<const SessionMmrHistory>(mmrHistory);
}

void MatchState::SyncSessionMmrChange() {
    sessionTotals.mmrChangeByPlaylist = mmrHistory.CalculateSessionChanges();
    sessionTotals.totalMmrChange = static_cast<float>(CalculateTrackedSessionMmrChange(sessionTotals.mmrChangeByPlaylist));
}

void MatchState::SelectLocalIdentity(const std::string& primaryId) {
    mmrHistory.SelectMmrOwner(primaryId);
    myPrimaryId = primaryId;
    const auto local = roster.find(primaryId);
    myTeam = primaryId.empty() || local == roster.end() ? -1 : local->second.team;
    SyncSessionMmrChange();
    PublishMmrHistory();
}

void MatchState::AddPendingMatchNotice(SessionMatchSummary match) {
    auto notices = pendingMatchNotices ? std::make_shared<std::vector<PendingMatchNotice>>(*pendingMatchNotices)
                                       : std::make_shared<std::vector<PendingMatchNotice>>();
    const uint64_t sequence = notices->empty() ? 1 : notices->back().sequence + 1;
    if (notices->size() == static_cast<size_t>(kPreviousGamesMaxLimit)) notices->erase(notices->begin());
    notices->push_back({sequence, std::move(match)});
    pendingMatchNotices = std::move(notices);
}

bool MatchState::StartNewSession(int64_t endedAtUnix) {
    const bool captureRecap = sessionTotals.wins + sessionTotals.losses > 0;
    if (captureRecap) {
        auto matchGuids = std::move(sessionMatchGuids);
        for (const auto& [playlist, history] : mmrHistory.playlists) {
            for (const auto& point : history.matches) {
                if (!point.matchGuid.empty() && std::find(matchGuids.begin(), matchGuids.end(), point.matchGuid) == matchGuids.end())
                    matchGuids.push_back(point.matchGuid);
            }
        }
        const auto& account = myPrimaryId.empty() ? mmrHistory.mmrOwnerPrimaryId : myPrimaryId;
        const int64_t startedAt = sessionStartedAtUnix > 0 ? (std::min)(sessionStartedAtUnix, endedAtUnix) : 0;
        lastSessionRecap = {
            .valid = true,
            .endedAtUnix = endedAtUnix,
            .totals = std::move(sessionTotals),
            .gamemodes = std::move(sessionGamemodes),
            .sessionGeneration = sessionGeneration,
            .mmrOwnerPrimaryId = mmrHistory.mmrOwnerPrimaryId.empty() ? account : mmrHistory.mmrOwnerPrimaryId,
            .playlistInitialMmr = mmrHistory.PlaylistBaselines(),
            .id = 0,
            .account = account,
            .startedAtUnix = startedAt,
            .source = "live",
            .matchGuids = std::move(matchGuids)};
    }

    static_cast<MatchSessionState&>(*this) = {};
    sessionGeneration++;
    mmrHistory.ResetSessionMmr();
    PublishMmrHistory();
    return captureRecap;
}

bool MatchState::CloseIdleSession(int64_t nowUnix) {
    if (sessionTotals.wins + sessionTotals.losses <= 0 || lastMatchEndedAtUnix <= 0) return false;
    if (!Insights::StartsNewSession(lastMatchEndedAtUnix, nowUnix, true)) return false;
    return StartNewSession(lastMatchEndedAtUnix);
}

void MatchState::ClearActiveMatchOnDisconnect() {
    static_cast<ActiveMatchState&>(*this) = {};
    departedRoster.clear();
    matchGuid.clear();
    matchSummaryOvertimeSeconds = 0.0f;
    inGoalReplay = false;
    firstCountdownOfMatchMs = 0;
    lastCountdownMs = 0;
    lastGoalMs = 0;
    lastMatchStartMs = 0;
    matchEvents.clear();
    ResetTiming();
}

void MatchState::ResetTiming() {
    regulationClockStart.reset();
    regulationClockLatest = 0.0f;
    overtimeStartedAtMs.reset();
    currentPauseStartMs.reset();
    pauseIntervals.clear();
    hasObservedMatchClock = false;
    lastMatchClockSampleAtMs = 0;
}

float MatchState::PausedSecondsWithin(int64_t windowStartMs, int64_t windowEndMs) const {
    if (windowEndMs <= windowStartMs) return 0.0f;
    int64_t totalPausedMs = 0;
    for (const auto& interval : pauseIntervals) {
        const int64_t overlapStart = (std::max)(windowStartMs, interval.startMs);
        const int64_t overlapEnd = (std::min)(windowEndMs, interval.endMs);
        if (overlapEnd > overlapStart) {
            totalPausedMs += (overlapEnd - overlapStart);
        }
    }
    if (currentPauseStartMs.has_value()) {
        const int64_t overlapStart = (std::max)(windowStartMs, *currentPauseStartMs);
        const int64_t overlapEnd = windowEndMs;
        if (overlapEnd > overlapStart) {
            totalPausedMs += (overlapEnd - overlapStart);
        }
    }
    return static_cast<float>(totalPausedMs) / 1000.0f;
}
