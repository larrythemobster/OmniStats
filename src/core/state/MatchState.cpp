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

void MatchState::SyncSessionMmrChange() {
    sessionTotals.SetRating(SessionRating::Fold(ratingMembers, mmrOwnerPrimaryId, false));
}

MatchSessionState& MatchState::SessionFor(const std::string& account) {
    if (account == myPrimaryId) return *this;
    return m_inactiveSessions[account].live;
}

SessionRecap* MatchState::PreviousSessionFor(const std::string& account) {
    if (account == myPrimaryId) return &lastSessionRecap;
    const auto it = m_inactiveSessions.find(account);
    return it == m_inactiveSessions.end() ? nullptr : &it->second.previous;
}

std::string MatchState::RatingGeneration(const std::string& account) const {
    return ratingRun.empty() ? std::string{} : ratingRun + ":" + std::to_string(sessionGeneration) + ":" + account;
}

void MatchState::RefreshInactiveMatchGuids() {
    // Backfill must not archive a still-open session while its account is hidden.
    inactiveSessionMatchGuids.reset();
    std::shared_ptr<std::vector<std::string>> guids;
    for (const auto& [account, session] : m_inactiveSessions) {
        const auto& ids = session.live.sessionMatchGuids;
        if (ids.empty()) continue;
        if (!guids) guids = std::make_shared<std::vector<std::string>>();
        guids->insert(guids->end(), ids.begin(), ids.end());
    }
    inactiveSessionMatchGuids = std::move(guids);
}

void MatchState::RecordKickoffTouch(const KickoffRecord& kickoff) {
    if (!kickoff.firstTouchSeconds) return;
    const auto record = [&](std::optional<float>& fastest) {
        if (!fastest || *kickoff.firstTouchSeconds < *fastest) fastest = kickoff.firstTouchSeconds;
    };
    const bool self = kickoff.HasFirstTouchBy(myPrimaryId);
    if (self) record(currentMatch.kickoffFirstTouchSecondsSelf);
    if (!self || !kickoff.additionalFirstTouches.empty()) record(currentMatch.kickoffFirstTouchSecondsOthers);
}

void MatchState::SelectLocalIdentity(const std::string& primaryId) {
    const auto local = roster.find(primaryId);
    const bool known = !primaryId.empty() && local != roster.end();
    if (myPrimaryId != primaryId) {
        auto& session = static_cast<MatchSessionState&>(*this);
        if (!myPrimaryId.empty()) {
            m_inactiveSessions[myPrimaryId] = {std::move(session), std::move(lastSessionRecap)};
            session = {};
            lastSessionRecap = {};
        }
        if (auto next = m_inactiveSessions.extract(primaryId); next) {
            session = std::move(next.mapped().live);
            lastSessionRecap = std::move(next.mapped().previous);
        }
        RefreshInactiveMatchGuids();

        preMatchMmrByGuid.clear();
        localPlayerWasActive = inMatch && known && !spectating;
        localPlayerPresenceObserved = false;
        localPlayerPresentInLatestUpdate = false;
        explicitLocalForfeit = false;
        lastConfirmedLocalAccount.clear();
        summaryMatchGeneration.reset();
        currentMatch.goalsSelf = known ? local->second.goals : 0;
        currentMatch.shotsSelf = known ? local->second.shots : 0;
        currentMatch.assistsSelf = known ? local->second.assists : 0;
        currentMatch.savesSelf = known ? local->second.saves : 0;
        currentMatch.demosSelf = known ? local->second.demos : 0;
        currentMatch.maxGoalSpeedSelf = known ? local->second.maxGoalSpeed : 0;
        currentMatch.fastestGoalTimeSelf = known ? local->second.fastestGoalTime : 0;
        currentMatch.maxBallSpeedSelf = currentMatch.maxImpactForceSelf = 0.0f;
        myPrimaryId = primaryId;
        currentMatch.kickoffFirstTouchSecondsSelf.reset();
        currentMatch.kickoffFirstTouchSecondsOthers.reset();
        for (const auto& kickoff : analytics.Kickoffs())
            RecordKickoffTouch(kickoff);
        currentMatch.demoedSelf = currentMatch.crossbarsSelf = currentMatch.ownGoalsSelf = currentMatch.boostPickedUpSelf = 0;
    }
    mmrOwnerPrimaryId = primaryId;
    myTeam = known ? local->second.team : -1;
    SyncSessionMmrChange();
}

void MatchState::ClearLocalHistory() {
    MatchState fresh;
    fresh.version = version;
    fresh.rosterMetadataVersion = rosterMetadataVersion;
    fresh.recapSequence = recapSequence;
    fresh.summarySequence = summarySequence;
    fresh.hideOverlaySequence = hideOverlaySequence;
    fresh.sessionGeneration = sessionGeneration + 1;
    fresh.activeMatchGeneration = fresh.nextMatchGeneration = (std::max)(activeMatchGeneration, nextMatchGeneration) + 1;
    fresh.ratingRun = std::move(ratingRun);
    // Terminal GUIDs suppress duplicate events from the game after deletion.
    fresh.finalizedMatchGuids = std::move(finalizedMatchGuids);
    if (!matchGuid.empty()) fresh.finalizedMatchGuids.insert(std::move(matchGuid));
    for (const auto& [guid, pending] : pendingDestroyedMatches)
        fresh.finalizedMatchGuids.insert(guid);
    fresh.sessionTotals.SetRating({});
    *this = std::move(fresh);
}

bool MatchState::StartNewSession(int64_t endedAtUnix, std::vector<SessionRecap>* otherRecaps) {
    const auto capture = [&](const std::string& account, MatchSessionState& session, SessionRecap& recap) {
        const bool played = session.sessionTotals.wins + session.sessionTotals.losses > 0;
        const bool pending = !played && std::ranges::any_of(ratingMembers, [&](const auto& member) {
            return member.account == account && member.outcomePending;
        });
        if (played || pending) {
            const auto start = session.sessionStartedAtUnix;
            recap = {
                .valid = played,
                .endedAtUnix = endedAtUnix,
                .totals = std::move(session.sessionTotals),
                .gamemodes = std::move(session.sessionGamemodes),
                .sessionGeneration = sessionGeneration,
                .mmrOwnerPrimaryId = account,
                .account = account,
                .startedAtUnix = start > 0 ? (std::min)(start, endedAtUnix) : 0,
                .matchGuids = std::move(session.sessionMatchGuids),
                .ratingGeneration = RatingGeneration(account)};
            for (auto& member : ratingMembers) {
                if (member.account == account) recap.ratingMembers.push_back(std::move(member));
            }
            recap.totals.SetRating(SessionRating::Fold(recap.ratingMembers, account, true));
        }
        session = {};
        return played;
    };

    const auto& owner = myPrimaryId.empty() ? mmrOwnerPrimaryId : myPrimaryId;
    const bool captured = capture(owner, *this, lastSessionRecap);
    for (auto& [account, session] : m_inactiveSessions) {
        if (capture(account, session.live, session.previous) && otherRecaps)
            otherRecaps->push_back(session.previous);
    }
    inactiveSessionMatchGuids.reset();
    sessionTotals.SetRating({});
    ++sessionGeneration;
    ratingMembers.clear();
    m_graphInputs.clear();
    m_graphDirty = false;
    return captured;
}

bool MatchState::CloseIdleSession(int64_t nowUnix, std::vector<SessionRecap>* otherRecaps) {
    auto latest = lastMatchEndedAtUnix;
    for (const auto& [account, session] : m_inactiveSessions)
        latest = (std::max)(latest, session.live.lastMatchEndedAtUnix);
    if (latest <= 0 || !Insights::StartsNewSession(latest, nowUnix, true)) return false;
    return StartNewSession(latest, otherRecaps);
}

void MatchState::ClearActiveMatchOnDisconnect(InterruptedMatch* interrupted) {
    if (interrupted) {
        interrupted->active = std::move(static_cast<ActiveMatchState&>(*this));
        interrupted->timeline = static_cast<MatchTimeline&>(*this);
        interrupted->runtime = std::move(static_cast<MatchRuntime&>(*this));
        interrupted->matchGuid = std::move(matchGuid);
    }
    static_cast<ActiveMatchState&>(*this) = {};
    static_cast<MatchRuntime&>(*this) = {};
    roundActive = false;
    matchGuid.clear();
    // A finished summary can still be on screen when the feed goes quiet in the menu.
    if (summaryMatchGeneration) {
        lastMatchStartMs = firstCountdownOfMatchMs = lastCountdownMs = lastGoalMs = 0;
        inGoalReplay = false;
    } else {
        static_cast<MatchTimeline&>(*this) = {};
        matchSummaryOvertimeSeconds = 0.0f;
    }
    // Two boost readings on opposite sides of the outage are not a pickup.
    lastPlayerBoost.clear();
    boostRespawnPending.clear();
}

void MatchState::RestoreInterruptedMatch(InterruptedMatch&& interrupted) {
    static_cast<ActiveMatchState&>(*this) = std::move(interrupted.active);
    static_cast<MatchTimeline&>(*this) = interrupted.timeline;
    static_cast<MatchRuntime&>(*this) = std::move(interrupted.runtime);
    matchGuid = std::move(interrupted.matchGuid);
    missingGuidAssociationBlockedByReconnect = false;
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
