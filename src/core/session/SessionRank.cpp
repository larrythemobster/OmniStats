#include "core/session/SessionCore.hpp"

#include "core/state/LiveMatchStore.hpp"
#include "core/state/SessionState.hpp"

#include <algorithm>
#include <limits>

namespace {
    const PlaylistMmrHistory& PlaylistHistory(const stores::HistoryData& data, const MMRRequest& req) {
        static const PlaylistMmrHistory empty;
        if (const auto* account = data.FindAccountHistory(req.primaryId)) {
            if (const auto* playlist = account->FindPlaylist(req.playlist)) return *playlist;
        }
        return empty;
    }

    MMRRequest FromRecord(const PendingPostMatchRecord& record) {
        return {.primaryId = record.primaryId,
                .reason = MMRRequestReason::PostMatch,
                .matchGuid = record.matchGuid,
                .playlist = record.playlist,
                .previousMmr = record.preMatchMmr,
                .previousMatches = record.preMatchMatchesPlayed,
                .previousMmrIsPlaylistSpecific = record.preMatchMmrIsPlaylistSpecific,
                .won = record.won,
                .resultKnown = record.resultKnown,
                .sessionGeneration = record.sessionGeneration};
    }

    int Rating(const std::map<std::string, int>& ratings, const std::string& playlist, int missing) {
        const auto it = ratings.find(playlist);
        return it != ratings.end() ? it->second : missing;
    }
}

SideEffects SessionCore::PrepareEffects(SideEffects effects) {
    if (const auto& resolved = effects.resolvedDestroyedMatch) {
        m_reconciler.ResolvePendingDestroyedMatch(resolved->matchGuid, resolved->won);
    }
    const auto snapshot = m_state.liveMatch->GetSnapshot();
    std::erase_if(effects.fetchMmrQueue, [&](const auto& player) {
        const auto& id = player.first;
        if (m_cacheValid && id == m_cachedAccount && m_cachedSession == snapshot->sessionGeneration &&
            MmrPublisher::PublishCachedLocalRoster(m_state, id, m_cachedSession, m_localProfile.playlistMMRs,
                                                   m_localProfile.playlistTiers, m_localProfile.playlistMatches,
                                                   m_localProfile.bestMmr, m_localProfile.bestTier, m_localProfile.totalWins)) {
            return true;
        }
        const auto pending = m_reconciler.PendingGuidsForPlayer(id);
        return std::any_of(pending.begin(), pending.end(), [&](const auto& guid) { return m_postMatchRetries.contains(guid); });
    });

    const auto admit = [&](const auto& refresh) {
        return !refresh.primaryId.empty() && !refresh.matchGuid.empty() && !refresh.playlist.empty() &&
               !m_reconciler.GetRecord(refresh.matchGuid) && !m_reconciler.IsCompletedPostMatch(refresh.matchGuid);
    };
    const auto registerFetch = [&](const auto& refresh, bool provisional) {
        if (m_cachedAccount == refresh.primaryId) m_cacheValid = false;
        auto request = FromRecord(*m_reconciler.GetRecord(refresh.matchGuid));
        request.name = refresh.name;
        m_postMatchRetries.emplace(request.matchGuid, request.retriesRemaining);
        if (provisional) ApplyProvisional(request, effects);
        effects.fetchPostMatch = std::move(request);
    };

    if (const auto& pending = effects.pendingDestroyedMatch; pending && pending->validCompetitiveMatch && admit(*pending)) {
        m_reconciler.EnqueuePendingDestroyedMatch(*pending, snapshot->sessionGeneration);
        registerFetch(*pending, true);
    } else if (const auto& post = effects.postMatchMmrRefresh; post && admit(*post)) {
        m_reconciler.EnqueuePostMatch(post->primaryId, post->matchGuid, post->playlist, post->previousMmr,
                                      post->previousMatches, post->previousMmrIsPlaylistSpecific, post->won,
                                      snapshot->sessionGeneration);
        registerFetch(*post, post->provisionalImmediately);
    }
    return effects;
}

void SessionCore::ApplyProvisional(const MMRRequest& req, SideEffects& effects) {
    m_state.history.Mutate([&](stores::HistoryData& data) {
        m_state.liveMatch->Update([&](MatchState& match) {
            if (req.sessionGeneration != match.sessionGeneration) return;
            const auto& history = PlaylistHistory(data, req);
            auto result = m_reconciler.EnsureProvisionalPoint(req, req.previousMmr, req.previousMmr, req.previousMatches,
                                                              history.samples, history.initialMmr.value_or(0));
            if (!result.applied) return;
            MmrPublisher::PublishProvisionalPointLocked(data, result.publication, match);
            if (result.dbUpdate) effects.ratingUpdates.push_back(std::move(*result.dbUpdate));
        });
    });
}

bool SessionCore::Reconcile(const PendingPostMatchRecord& record, int fetchedMmr, int fetchedMatches, bool finalPass,
                            const ReducerContext& context, SideEffects& effects) {
    const auto req = FromRecord(record);
    if (m_cachedAccount == req.primaryId) {
        m_reconciler.AdoptCachedPreMatchBaseline(req.matchGuid, Rating(m_localProfile.playlistMMRs, req.playlist, 0),
                                                 Rating(m_localProfile.playlistMatches, req.playlist, -1), fetchedMatches);
    }
    bool confirmed = false;
    m_state.history.Mutate([&](stores::HistoryData& data) {
        m_state.liveMatch->Update([&](MatchState& match) {
            const auto& history = PlaylistHistory(data, req);
            auto result = m_reconciler.ReconcileTrackerResponse(req, fetchedMmr, fetchedMatches, history.samples,
                                                                match.sessionGeneration, match.myPrimaryId, match.inMatch,
                                                                match.matchFinalized, &history.matches, history.initialMmr.value_or(0));
            confirmed = result.requestConfirmed;
            MmrReconciler::ProvisionalResult provisional;
            if (!confirmed && finalPass && req.sessionGeneration == match.sessionGeneration) {
                int baseline = req.previousMmr;
                if (baseline <= 0) {
                    const auto player = match.roster.find(req.primaryId);
                    if (player != match.roster.end()) baseline = Rating(player->second.playlists, req.playlist, 0);
                }
                provisional = m_reconciler.EnsureProvisionalPoint(req, baseline, fetchedMmr, fetchedMatches,
                                                                  history.samples, history.initialMmr.value_or(0));
            }
            if (result.applied) {
                if (auto recap = MmrPublisher::PublishReconciledPointsLocked(data, result.publication, match)) {
                    effects.updateSession = std::move(recap);
                }
                if (m_cachedAccount == req.primaryId) {
                    if (fetchedMatches >= 0) {
                        m_localProfile.playlistMMRs[req.playlist] = fetchedMmr;
                        m_localProfile.playlistMatches[req.playlist] = fetchedMatches;
                    } else {
                        m_localProfile.playlistMatches.erase(req.playlist);
                    }
                }
            }
            for (auto& confirmation : result.confirmations) {
                auto finalized = TelemetryReducer::ConfirmPendingDestroyedMatch(match, confirmation.matchGuid, confirmation.won, context);
                if (finalized.saveMatch) {
                    if (effects.saveMatch)
                        effects.additionalMatchSaves.push_back(std::move(finalized.saveSnapshot));
                    else
                        effects.saveSnapshot = std::move(finalized.saveSnapshot);
                    effects.saveMatch = true;
                }
                if (finalized.updateSession) effects.updateSession = std::move(finalized.updateSession);
                if (finalized.pushDiscord) {
                    effects.discordSnapshot = std::move(finalized.discordSnapshot);
                    effects.pushDiscord = true;
                }
                for (auto& player : finalized.fetchEncounterQueue)
                    effects.fetchEncounterQueue.push_back(std::move(player));
                for (auto& update : confirmation.ratingUpdates)
                    effects.ratingUpdates.push_back(std::move(update));
            }
            for (auto& update : result.dbUpdates)
                effects.ratingUpdates.push_back(std::move(update));
            if (provisional.applied) {
                MmrPublisher::PublishProvisionalPointLocked(data, provisional.publication, match);
                if (provisional.dbUpdate) effects.ratingUpdates.push_back(std::move(*provisional.dbUpdate));
            }
        });
    });
    return confirmed;
}

SideEffects SessionCore::ApplyPostMatchResult(PostMatchResult result, const ReducerContext& context, bool draining) {
    auto& req = result.request;
    const auto attempt = m_postMatchRetries.find(req.matchGuid);
    if (attempt == m_postMatchRetries.end() || req.retriesRemaining > attempt->second) return {};

    SideEffects effects;
    const auto record = m_reconciler.GetRecord(req.matchGuid);
    if (record) {
        if (record->primaryId != req.primaryId || record->playlist != req.playlist ||
            record->sessionGeneration != req.sessionGeneration) return {};
        const int mmr = result.fetchedMmr;
        const int matches = result.fetchedMatches;
        if (!result.profile && (req.retriesRemaining == 0 || mmr == 0)) {
            Reconcile(*record, mmr, matches, true, context, effects);
            m_postMatchRetries.erase(attempt);
            return effects;
        }
        if (!Reconcile(*record, mmr, matches, false, context, effects)) {
            if (req.retriesRemaining > 0) {
                if (!draining) {
                    attempt->second = req.retriesRemaining - 1;
                    effects.retryPostMatch = RetryPostMatch{std::move(req), m_rankTimings.stalePostMatchRetryDelay};
                }
                return effects;
            }
            Reconcile(*m_reconciler.GetRecord(req.matchGuid), mmr, matches, true, context, effects);
        }
    } else if (!m_reconciler.IsCompletedPostMatch(req.matchGuid)) {
        return {};
    }

    m_postMatchRetries.erase(attempt);
    if (result.profile) {
        req.sessionGeneration = req.dispatchSessionGeneration;
        ApplyProfileResult(std::move(req), std::move(*result.profile), context, effects);
    }
    return effects;
}

void SessionCore::ApplyProfileResult(MMRRequest req, NormalizedProfileResult profile, const ReducerContext& context,
                                     SideEffects& effects) {
    const auto snapshot = m_state.liveMatch->GetSnapshot();
    const bool isLocal = req.primaryId == snapshot->myPrimaryId;
    if (isLocal && req.reason == MMRRequestReason::Roster) {
        for (const auto& pending : m_reconciler.PendingRequestsForPlayer(req.primaryId, req.sessionGeneration)) {
            const auto mmr = profile.playlistMMRs.find(pending.playlist);
            if (mmr == profile.playlistMMRs.end()) continue;
            Reconcile(*m_reconciler.GetRecord(pending.matchGuid), mmr->second,
                      Rating(profile.playlistMatches, pending.playlist, -1), true, context, effects);
        }
    }

    std::unordered_set<std::string> awaiting;
    for (const auto& pending : m_reconciler.PendingRequestsForPlayer(req.primaryId, (std::numeric_limits<uint64_t>::max)())) {
        awaiting.insert(pending.playlist);
    }
    MmrPublisher::PublishProfileResult(m_state, req, profile, &awaiting);
    if (isLocal && req.sessionGeneration == snapshot->sessionGeneration && awaiting.empty()) {
        if (profile.totalWins < 0) profile.totalWins = m_localProfile.totalWins;
        m_localProfile = std::move(profile);
        m_cachedAccount = std::move(req.primaryId);
        m_cachedSession = req.sessionGeneration;
        m_cacheValid = true;
    }
}
