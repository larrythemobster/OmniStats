#include "core/reducer/TelemetryReducer.hpp"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>

#include "core/config/Config.hpp"
#include "core/config/Constants.hpp"
#include "core/game/GamemodeUtils.hpp"
#include "core/game/Insights.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "core/reducer/TelemetryReducerDetail.hpp"
#include "core/state/SessionAggregate.hpp"
#include "utils/PrivacyLog.hpp"

using namespace TelemetryReducerDetail;

namespace {
    constexpr std::optional<int> RankedExitWinner(int localTeam, const std::array<int, 2>& score, bool localForfeit,
                                                  std::span<const TelemetryEvents::ForfeitScope> scopes) {
        const int opponent = 1 - localTeam;
        if (localForfeit) return opponent;
        for (const auto& scope : scopes) {
            if (scope.forfeit && scope.forfeitTeam == opponent) return localTeam;
        }
        // A quick exit can precede the forfeit flag. A lead alone doesn't prove a win.
        if (score[localTeam] < score[opponent]) return opponent;
        return std::nullopt;
    }

    std::string FormatPendingMatchHistoryMode(const std::string& mode) {
        if (PlaylistMetadata::IsRankedMode(mode)) return PlaylistMetadata::FindRatingMode(mode)->historyLabel;
        return mode.empty() ? "Unknown" : mode;
    }
}

namespace TelemetryReducerDetail {

    void RecordTerminalMatchGuid(MatchState& state, const std::string& matchGuid) {
        if (!matchGuid.empty()) {
            state.finalizedMatchGuids.insert(matchGuid);
        }
    }

    void MarkDestroyedMatchVoid(MatchState& state,
                                const std::string& reason,
                                SideEffects& effects) {
        RecordTerminalMatchGuid(state, state.matchGuid);
        state.lastMatchWasVoid = true;
        state.lastMatchVoidReason = reason;
        state.matchSummaryScore = state.score;
        state.matchSummaryMyTeam = state.myTeam;
        state.matchSummaryWinnerTeam = -1;
        state.matchSummaryOvertimeSeconds = 0.0f;
        state.matchFinalized = true;
        std::cout << "[Event] MATCH VOIDED: " << reason << "\n";
        effects.pushDiscord = true;
        effects.discordSnapshot = TelemetryReducer::BuildDiscordSnapshot(state);
    }

    void AddMatchToSessionTotals(const CapturedMatch& match,
                                 bool iWon,
                                 SessionTotals& sessionTotals,
                                 std::map<std::string, GamemodeStat>& sessionGamemodes) {
        const auto& currentMatch = match.stats;
        OrdinaryMatchInput input{
            .wins = iWon ? 1 : 0,
            .losses = iWon ? 0 : 1,
            .goals = currentMatch.goalsSelf,
            .saves = currentMatch.savesSelf,
            .savesTotal = currentMatch.saves,
            .shots = currentMatch.shotsSelf,
            .shotsTotal = currentMatch.shots,
            .demos = currentMatch.demosSelf,
            .demosTotal = currentMatch.demos,
            .demoed = currentMatch.demoedSelf,
            .assists = currentMatch.assistsSelf,
            .assistsTotal = currentMatch.assists,
            .crossbars = currentMatch.crossbarsSelf,
            .crossbarsTotal = currentMatch.crossbars,
            .maxGoalSpeed = currentMatch.maxGoalSpeed,
            .maxGoalSpeedSelf = currentMatch.maxGoalSpeedSelf,
            .maxBallSpeed = currentMatch.maxBallSpeed,
            .maxBallSpeedSelf = currentMatch.maxBallSpeedSelf,
            .maxImpactForce = currentMatch.maxImpactForce,
            .maxImpactForceSelf = currentMatch.maxImpactForceSelf,
            .fastestGoalTime = currentMatch.fastestGoalTime,
            .fastestGoalTimeSelf = currentMatch.fastestGoalTimeSelf,
            .ownGoals = currentMatch.ownGoals,
            .ownGoalsSelf = currentMatch.ownGoalsSelf,
            .boostPickedUp = currentMatch.boostPickedUpSelf,
        };

        int teamGoalsThisMatch = 0;
        if (match.mode != "1v1") {
            if (match.myTeam == 0 || match.myTeam == 1) {
                teamGoalsThisMatch = match.score[match.myTeam];
            }
            if (teamGoalsThisMatch <= 0) {
                for (const auto& [primaryId, player] : match.roster) {
                    if (player.team == match.myTeam) {
                        teamGoalsThisMatch += player.goals;
                    }
                }
            }
        }
        input.SetParticipation(match.mode, teamGoalsThisMatch);
        std::set<std::string, std::less<>> unknownFields;
        SessionAggregate::Add(input, sessionTotals, unknownFields);

        if (GamemodeUtils::IsSessionBreakdownMode(match.mode)) {
            auto& gamemode = sessionGamemodes[match.mode];
            if (iWon) {
                gamemode.wins++;
            } else {
                gamemode.losses++;
            }
            gamemode.total++;
        }
    }

    void FinalizeCapturedMatch(MatchState& state,
                               CapturedMatch match,
                               int winnerTeam,
                               TelemetryReducer::MatchFinalizeSource source,
                               bool enqueueMmrRefresh,
                               SideEffects& effects,
                               const ReducerContext& ctx) {
        if (!match.matchGuid.empty() && state.finalizedMatchGuids.count(match.matchGuid) != 0) {
            std::cout << "[TelemetryReducer] Skipping duplicate match save for guid.\n";
            return;
        }
        RecordTerminalMatchGuid(state, match.matchGuid);
        const auto decision = TelemetryReducer::ClassifyMatchEnd(match, winnerTeam);
        const bool isCurrentMatch =
            match.matchGeneration == state.activeMatchGeneration && match.myPrimaryId == state.myPrimaryId &&
            match.matchGuid == state.matchGuid;
        if (isCurrentMatch) {
            state.matchFinalized = true;
            state.lastMatchWasVoid = !decision.shouldCount;
            state.lastMatchVoidReason = decision.voidReason;
            state.matchSummaryScore = match.score;
            state.matchSummaryMyTeam = match.myTeam;
            state.matchSummaryWinnerTeam = winnerTeam;
            state.matchSummaryOvertimeSeconds = match.overtimeSeconds;
            const int64_t nowMs = ctx.nowMs;
            if (state.lastMatchEndMs <= 0) {
                state.lastMatchEndMs = nowMs;
            }
            state.inGoalReplay = false;
            ++state.summarySequence;
            state.summaryMatchGeneration = match.matchGeneration;
            const int64_t podiumMs = state.lastPodiumMs;
            const int64_t matchStartMs = state.lastMatchStartMs;
            const int64_t summaryStartMs =
                (podiumMs > 0 && (matchStartMs <= 0 || podiumMs >= matchStartMs)) ? podiumMs : nowMs;
            state.matchSummaryStartMs = summaryStartMs;
            state.ResetTiming();
        }

        if (!decision.shouldPersist) {
            if (!decision.voidReason.empty()) {
                std::cout << "[Event] MATCH VOIDED: " << decision.voidReason << "\n";
            }
            if (isCurrentMatch) {
                effects.pushDiscord = true;
                effects.discordSnapshot = TelemetryReducer::BuildDiscordSnapshot(state);
            }
            return;
        }

        const bool iWon = decision.iWon;

        const int64_t matchEndedUnix = match.endedAtUnixMs > 0 ? match.endedAtUnixMs / 1000 : 0;

        if (match.sessionGeneration == state.sessionGeneration) {
            auto& session = state.SessionFor(match.myPrimaryId);
            AddMatchToSessionTotals(match, iWon, session.sessionTotals, session.sessionGamemodes);
            auto outcomes = session.finalizedSessionMatches
                                ? std::make_shared<std::vector<SessionMatchSummary>>(*session.finalizedSessionMatches)
                                : std::make_shared<std::vector<SessionMatchSummary>>();
            SessionMatchSummary summary;
            summary.account = match.myPrimaryId;
            summary.matchGuid = match.matchGuid;
            summary.mode = FormatPendingMatchHistoryMode(match.mode);
            summary.ourScore = match.score[match.myTeam == 1 ? 1 : 0];
            summary.theirScore = match.score[match.myTeam == 1 ? 0 : 1];
            summary.win = iWon;
            summary.endedAtUnix = matchEndedUnix;
            const auto position = std::upper_bound(outcomes->begin(), outcomes->end(), matchEndedUnix,
                                                   [](int64_t time, const auto& entry) { return time < entry.endedAtUnix; });
            outcomes->insert(position, std::move(summary));
            session.finalizedSessionMatches = std::move(outcomes);
            if (matchEndedUnix > 0) {
                if (session.sessionStartedAtUnix <= 0 || matchEndedUnix < session.sessionStartedAtUnix) {
                    session.sessionStartedAtUnix = matchEndedUnix;
                }
                session.lastMatchEndedAtUnix = (std::max)(session.lastMatchEndedAtUnix, matchEndedUnix);
            }
            if (!match.matchGuid.empty()) {
                session.sessionMatchGuids.push_back(match.matchGuid);
                if (match.myPrimaryId != state.myPrimaryId) state.RefreshInactiveMatchGuids();
            }
        } else if (auto* previous = state.PreviousSessionFor(match.myPrimaryId);
                   previous && previous->sessionGeneration == match.sessionGeneration &&
                   (previous->valid || !previous->ratingMembers.empty())) {
            auto& recap = *previous;
            recap.valid = true;
            if (matchEndedUnix > 0 && (recap.startedAtUnix <= 0 || matchEndedUnix < recap.startedAtUnix))
                recap.startedAtUnix = matchEndedUnix;
            AddMatchToSessionTotals(match, iWon, recap.totals, recap.gamemodes);
            if (!match.matchGuid.empty() &&
                std::find(recap.matchGuids.begin(), recap.matchGuids.end(), match.matchGuid) ==
                    recap.matchGuids.end()) {
                recap.matchGuids.push_back(match.matchGuid);
            }
            effects.updateSession = recap;
        }

        if (match.myPrimaryId == state.myPrimaryId) {
            for (const auto& [primaryId, player] : match.roster) {
                if (primaryId == match.myPrimaryId || primaryId.rfind("Unknown|", 0) == 0) continue;
                effects.fetchEncounterQueue.push_back(primaryId);
            }
        }

        bool hasLocalRefresh = false;
        if (enqueueMmrRefresh) {
            PostMatchMmrRefresh refresh;
            hasLocalRefresh = BuildPostMatchMmrRefresh(match, iWon, refresh);
            if (hasLocalRefresh) {
                refresh.provisionalImmediately = (source == TelemetryReducer::MatchFinalizeSource::LocalForfeit);
                effects.postMatchMmrRefresh = std::move(refresh);
            }
            for (const auto& [primaryId, player] : match.roster) {
                if (player.team != match.myTeam) continue;
                if (hasLocalRefresh && primaryId == match.myPrimaryId) continue;
                effects.fetchMmrQueue.emplace_back(primaryId, player.name);
            }
        }

        MatchSaveSnapshot snapshot = TelemetryReducer::BuildMatchSaveSnapshot(match, winnerTeam, decision);
        snapshot.roster = std::move(match.roster);
        snapshot.localMmrNeedsReconciliation = hasLocalRefresh && ctx.config.ShouldReconcileMmr();

        effects.saveMatch = true;
        effects.saveSnapshot = std::move(snapshot);

        if (isCurrentMatch) {
            effects.pushDiscord = true;
            effects.discordSnapshot = TelemetryReducer::BuildDiscordSnapshot(state);
        }
    }

    void HandleMatchEnded(MatchState& state,
                          const TelemetryEvents::MatchEndedEvent& ev,
                          const ReducerContext& ctx,
                          SideEffects& effects) {
        const int winner = ev.winnerTeam;
        const std::string& eventMatchGuid = ev.matchGuid;
        const bool hasExplicitEventGuid = !eventMatchGuid.empty();
        const auto pendingIt = hasExplicitEventGuid
                                   ? state.pendingDestroyedMatches.find(eventMatchGuid)
                                   : state.pendingDestroyedMatches.end();
        if (hasExplicitEventGuid && pendingIt == state.pendingDestroyedMatches.end()) {
            AttachTerminalGuidToCurrent(state, eventMatchGuid);
        }

        if (pendingIt != state.pendingDestroyedMatches.end()) {
            if (winner != 0 && winner != 1) return;
            CapturedMatch match = std::move(pendingIt->second);
            state.pendingDestroyedMatches.erase(pendingIt);
            if (ev.hasTeamScores) match.score = ev.teamScores;
            const bool localForfeit =
                TelemetryEvents::HasExplicitLocalForfeitSignal(ev.forfeitScopes, match.myTeam) && winner != match.myTeam;
            const bool won = winner == match.myTeam;
            const std::string resolvedGuid = match.matchGuid;
            const std::string resolvedAccount = match.myPrimaryId;
            const int64_t resolvedTime = match.endedAtUnixMs;
            FinalizeCapturedMatch(state,
                                  std::move(match),
                                  winner,
                                  localForfeit ? TelemetryReducer::MatchFinalizeSource::LocalForfeit
                                               : TelemetryReducer::MatchFinalizeSource::MatchEnded,
                                  false,
                                  effects,
                                  ctx);
            effects.resolvedDestroyedMatch = ResolvedDestroyedMatch{.matchGuid = resolvedGuid, .won = won, .account = resolvedAccount, .endedAtUnixMs = resolvedTime};
            return;
        }

        bool targetsCurrent = hasExplicitEventGuid && eventMatchGuid == state.matchGuid;
        if (!hasExplicitEventGuid) {
            if (!state.inMatch || state.matchFinalized || !state.pendingDestroyedMatches.empty() ||
                !state.matchGuid.empty() || state.missingGuidAssociationBlockedByReconnect) {
                return;
            }
            targetsCurrent = true;
        }
        if (!targetsCurrent || !state.inMatch || state.matchFinalized) {
            return;
        }

        const int64_t nowMs = ctx.nowMs;
        state.inGoalReplay = false;
        state.lastMatchEndMs = nowMs;
        state.countdownSeenThisRound = false;
        state.roundActive = false;
        if (ev.hasTeamScores) state.score = ev.teamScores;
        const bool localForfeit =
            TelemetryEvents::HasExplicitLocalForfeitSignal(ev.forfeitScopes, state.myTeam) && winner != state.myTeam;
        TelemetryReducer::FinalizeMatch(state,
                                        winner,
                                        localForfeit ? TelemetryReducer::MatchFinalizeSource::LocalForfeit
                                                     : TelemetryReducer::MatchFinalizeSource::MatchEnded,
                                        ctx,
                                        effects);
    }

    void HandleMatchDestroyed(MatchState& state,
                              const TelemetryEvents::MatchDestroyedEvent& ev,
                              const ReducerContext& ctx,
                              SideEffects& effects) {
        const std::string& eventMatchGuid = ev.matchGuid;
        const bool hasExplicitEventGuid = !eventMatchGuid.empty();
        if (hasExplicitEventGuid) AttachTerminalGuidToCurrent(state, eventMatchGuid);

        if (state.inMatch) {
            if ((hasExplicitEventGuid && eventMatchGuid != state.matchGuid) ||
                (!hasExplicitEventGuid && (!state.pendingDestroyedMatches.empty() ||
                                           !state.matchGuid.empty() ||
                                           state.missingGuidAssociationBlockedByReconnect))) {
                return;
            }
        }

        state.roundActive = false;
        if (TelemetryEvents::HasExplicitLocalForfeitSignal(ev.forfeitScopes, state.myTeam)) state.explicitLocalForfeit = true;
        if (ev.hasTeamScores) state.score = ev.teamScores;

        if (!state.inMatch) {
            return;
        }

        state.inGoalReplay = false;
        state.firstCountdownOfMatchMs = 0;
        state.lastCountdownMs = 0;
        state.lastGoalMs = 0;
        state.lastMatchStartMs = 0;
        state.uiMatchGuid.clear();
        state.countdownSeenThisRound = false;

        const int authoritativeWinner = ev.winnerTeam.value_or(-1);
        if (!state.matchFinalized && (authoritativeWinner == 0 || authoritativeWinner == 1)) {
            TelemetryReducer::FinalizeMatch(
                state,
                authoritativeWinner,
                state.explicitLocalForfeit && authoritativeWinner != state.myTeam
                    ? TelemetryReducer::MatchFinalizeSource::LocalForfeit
                    : TelemetryReducer::MatchFinalizeSource::MatchDestroyed,
                ctx,
                effects);
        } else if (!state.matchFinalized) {
            std::string voidReason;
            const bool validEarlyCompetitiveExit =
                TelemetryReducer::IsValidEarlyCompetitiveExit(state, voidReason);
            if (!validEarlyCompetitiveExit) {
                MarkDestroyedMatchVoid(state, voidReason, effects);
            } else if (const auto winner = RankedExitWinner(state.myTeam, state.score, state.explicitLocalForfeit, ev.forfeitScopes)) {
                TelemetryReducer::FinalizeMatch(
                    state,
                    *winner,
                    *winner == state.myTeam ? TelemetryReducer::MatchFinalizeSource::MatchDestroyed
                                            : TelemetryReducer::MatchFinalizeSource::LocalForfeit,
                    ctx,
                    effects);
            } else {
                CapturedMatch pendingMatch = TelemetryReducer::CaptureMatch(state);
                PostMatchMmrRefresh refresh;
                if (!BuildPostMatchMmrRefresh(pendingMatch, false, refresh)) {
                    MarkDestroyedMatchVoid(state, "missing_local_tracker_identity", effects);
                } else {
                    const int localTeam = pendingMatch.myTeam;
                    const std::array<int, 2> matchScore = pendingMatch.score;
                    const bool disappeared = pendingMatch.localPlayerDisappeared;
                    const int64_t destroyedAtMs = pendingMatch.endedAtUnixMs;
                    PendingDestroyedMatchMmrRefresh pending{
                        .primaryId = refresh.primaryId,
                        .name = refresh.name,
                        .matchGuid = refresh.matchGuid,
                        .playlist = refresh.playlist,
                        .localTeam = localTeam,
                        .score = matchScore,
                        .previousMmr = refresh.previousMmr,
                        .previousMatches = refresh.previousMatches,
                        .previousMmrIsPlaylistSpecific = refresh.previousMmrIsPlaylistSpecific,
                        .localPlayerDisappeared = disappeared,
                        .finishedBeforeExit = pendingMatch.finishedBeforeExit,
                        .explicitLocalForfeit = pendingMatch.explicitLocalForfeit,
                        .destroyedAtUnixMs = destroyedAtMs,
                        .validCompetitiveMatch = true,
                        .counterScope = std::move(refresh.counterScope),
                        .previousRankAtMs = refresh.previousRankAtMs};

                    if (localTeam == 0 || localTeam == 1) {
                        const bool provisionalWin =
                            !disappeared && matchScore[localTeam] > matchScore[1 - localTeam];
                        const int provisionalWinner = provisionalWin ? localTeam : 1 - localTeam;
                        const TelemetryReducer::MatchEndDecision decision =
                            TelemetryReducer::ClassifyMatchEnd(pendingMatch, provisionalWinner);
                        if (decision.shouldPersist) {
                            MatchSaveSnapshot provisional =
                                TelemetryReducer::BuildMatchSaveSnapshot(pendingMatch, provisionalWinner, decision);
                            provisional.roster = pendingMatch.roster;
                            provisional.localMmrNeedsReconciliation = ctx.config.ShouldReconcileMmr();
                            provisional.resultPending = true;
                            effects.provisionalSaveSnapshot = std::move(provisional);
                        }
                    }

                    const std::string pendingGuid = pendingMatch.matchGuid;
                    state.pendingDestroyedMatches.emplace(pendingGuid, std::move(pendingMatch));
                    state.lastMatchWasVoid = true;
                    state.lastMatchVoidReason = "destroyed_pending_tracker_confirmation";
                    state.matchSummaryScore = state.score;
                    state.matchSummaryMyTeam = state.myTeam;
                    state.matchSummaryWinnerTeam = -1;
                    effects.pendingDestroyedMatch = std::move(pending);
                }
            }
        }

        state.ResetTiming();
        state.inMatch = false;
        state.arenaName.clear();
        state.arenaAsset.clear();
        state.myTeam = -1;
        state.inReplay = false;
        state.nonLiveReplayActive = false;
        std::cout << "[Event] Match Destroyed (Back to Menu)\n";
        effects.pushDiscord = true;
        effects.discordSnapshot = TelemetryReducer::BuildDiscordSnapshot(state);
    }

} // namespace TelemetryReducerDetail

void TelemetryReducer::FinalizeMatch(MatchState& state,
                                     int winnerTeam,
                                     MatchFinalizeSource source,
                                     const ReducerContext& context,
                                     SideEffects& effects) {
    const std::string matchGuid = state.matchGuid;
    if (state.matchFinalized || (!matchGuid.empty() && state.finalizedMatchGuids.count(matchGuid) > 0)) {
        std::cout << "[TelemetryReducer] Skipping duplicate save: match already finalized.\n";
        return;
    }

    FinalizeCapturedMatch(state, CaptureMatch(state), winnerTeam, source, true, effects, context);
}

MatchSaveSnapshot TelemetryReducer::BuildMatchSaveSnapshot(
    const CapturedMatch& match,
    int winnerTeam,
    const MatchEndDecision& decision) {
    MatchSaveSnapshot snapshot;
    static_cast<MatchSaveData&>(snapshot) = match;
    snapshot.gamemode = match.mode;
    snapshot.winnerTeam = winnerTeam;
    snapshot.validResult = decision.shouldPersist;
    snapshot.voidReason = decision.voidReason;
    snapshot.score[0] = match.score[0];
    snapshot.score[1] = match.score[1];
    snapshot.localStats = match.stats;
    return snapshot;
}

SideEffects TelemetryReducer::ConfirmPendingDestroyedMatch(
    MatchState& state,
    const std::string& matchGuid,
    bool won,
    const ReducerContext& context) {
    SideEffects effects;
    const auto pendingIt = state.pendingDestroyedMatches.find(matchGuid);
    if (pendingIt == state.pendingDestroyedMatches.end() ||
        state.finalizedMatchGuids.count(matchGuid) > 0) {
        std::cout << "[TelemetryReducer] Skipping duplicate destroyed-match confirmation.\n";
        return effects;
    }

    CapturedMatch match = std::move(pendingIt->second);
    state.pendingDestroyedMatches.erase(pendingIt);
    const int winnerTeam = (match.myTeam == 0 || match.myTeam == 1)
                               ? (won ? match.myTeam : 1 - match.myTeam)
                               : -1;
    FinalizeCapturedMatch(
        state,
        std::move(match),
        winnerTeam,
        MatchFinalizeSource::TrackerConfirmedDestroyed,
        false,
        effects,
        context);
    return effects;
}
