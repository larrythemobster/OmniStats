#include "core/state/MatchState.hpp"

#include "core/game/Insights.hpp"
#include "core/state/store/HistoryStore.hpp"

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

bool MatchState::StartNewSession(int64_t endedAtUnix, stores::HistoryData* history) {
    const bool captureRecap = sessionTotals.wins + sessionTotals.losses > 0;
    if (captureRecap) {
        std::vector<std::string> matchGuids = std::move(sessionMatchGuids);
        if (history) {
            for (const auto& [playlist, playlistHistory] : history->playlists) {
                for (const auto& pt : playlistHistory.matches) {
                    if (!pt.matchGuid.empty() &&
                        std::find(matchGuids.begin(), matchGuids.end(), pt.matchGuid) == matchGuids.end()) {
                        matchGuids.push_back(pt.matchGuid);
                    }
                }
            }
        }
        const std::string account = !myPrimaryId.empty()
                                        ? myPrimaryId
                                        : (history ? history->mmrOwnerPrimaryId : std::string{});
        const int64_t startedAt = sessionStartedAtUnix > 0 ? (std::min)(sessionStartedAtUnix, endedAtUnix) : 0;
        lastSessionRecap = {
            .valid = true,
            .endedAtUnix = endedAtUnix,
            .totals = std::move(sessionTotals),
            .gamemodes = std::move(sessionGamemodes),
            .sessionGeneration = sessionGeneration,
            .mmrOwnerPrimaryId = (history && !history->mmrOwnerPrimaryId.empty()) ? history->mmrOwnerPrimaryId : account,
            .playlistInitialMmr = history ? history->PlaylistBaselines() : std::map<std::string, int>{},
            .id = 0,
            .account = account,
            .startedAtUnix = startedAt,
            .source = "live",
            .matchGuids = std::move(matchGuids)};
    }

    static_cast<MatchSessionState&>(*this) = {};
    sessionGeneration++;
    if (history) {
        history->ResetSessionMmr();
    }
    return captureRecap;
}

bool MatchState::CloseIdleSession(int64_t nowUnix, stores::HistoryData& history) {
    if (sessionTotals.wins + sessionTotals.losses <= 0 || lastMatchEndedAtUnix <= 0) return false;
    if (!Insights::StartsNewSession(lastMatchEndedAtUnix, nowUnix, true)) return false;
    return StartNewSession(lastMatchEndedAtUnix, &history);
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
