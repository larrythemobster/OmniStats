#include "core/session/SessionCore.hpp"

#include "core/state/LiveMatchStore.hpp"
#include "core/state/SessionState.hpp"
#include "network/mmr/MmrService.hpp"
#include "core/game/PlaylistMetadata.hpp"

#include <algorithm>
#include <limits>

namespace {
    const PlaylistMmrHistory& PlaylistHistory(const SessionMmrHistory& data, const MMRRequest& req) {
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

    void PublishFetchedRoster(MatchState& match, const MMRRequest& req, const NormalizedProfileResult& profile,
                              int64_t receivedAtMs) {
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
    }

    SessionRating::Member* RatingMember(std::vector<SessionRating::Member>& members,
                                        std::string_view account, std::string_view guid) {
        const auto it = std::find_if(members.begin(), members.end(), [&](const auto& member) {
            return member.guid == guid && member.account == account;
        });
        return it == members.end() ? nullptr : &*it;
    }

    void AppendMember(MatchState& match, const std::optional<MatchRatingCapture>& capture,
                      std::string account, std::string guid, std::string key,
                      bool pending, std::optional<database::repository::MatchRatingAttribution> rating) {
        if (key.empty() || account.empty()) return;
        const auto order = capture ? capture->order : match.ratingMembers.empty() ? 1
                                                                                  : match.ratingMembers.back().order + 1;
        const auto compareOrder = [](const auto& member, int64_t n) { return member.order < n; };
        const auto it = std::lower_bound(match.ratingMembers.begin(), match.ratingMembers.end(), order, compareOrder);
        if (it != match.ratingMembers.end() && it->order == order) return;
        match.ratingMembers.insert(it, {order, std::move(account), std::move(guid), std::move(key), pending, std::move(rating)});
        match.SyncSessionMmrChange();
    }
}

void SessionCore::ResumeRatingWork(std::vector<RestorableRatingMatch> matches, MmrService* service) {
    std::unordered_set<std::string> requested;
    for (auto& match : matches) {
        if (service && requested.insert(match.match.account).second)
            service->Enqueue(match.match.account, match.name);
        m_reconciler.Restore(std::move(match));
    }
}

SideEffects SessionCore::PrepareEffects(SideEffects effects) {
    auto& live = *m_state.liveMatch;
    if (PrepareEffects(live.m_state, effects)) live.PublishSnapshot();
    return effects;
}

bool SessionCore::PrepareEffects(MatchState& match, SideEffects& effects) {
    bool changed = false;
    if (effects.selectMmrOwner) {
        match.SelectLocalIdentity(*effects.selectMmrOwner);
        changed = true;
    }
    if (effects.closeSessionIfInactiveAtUnix && match.CloseIdleSession(*effects.closeSessionIfInactiveAtUnix)) {
        effects.persistSession = match.lastSessionRecap;
        changed = true;
    }
    if (const auto& resolved = effects.resolvedDestroyedMatch) {
        const bool finalized = effects.saveMatch && effects.saveSnapshot.validResult;
        if (finalized)
            m_reconciler.ResolvePendingDestroyedMatch(resolved->matchGuid, resolved->won);
        else
            m_reconciler.VoidPendingDestroyedMatch(resolved->matchGuid);
        const auto applyResult = [&](std::vector<SessionRating::Member>& members) {
            if (finalized) {
                const auto entry = std::ranges::find(members, resolved->matchGuid, &SessionRating::Member::guid);
                if (entry == members.end()) return false;
                entry->outcomePending = false;
                return true;
            }
            return std::erase_if(members, [&](const auto& member) { return member.guid == resolved->matchGuid; }) != 0;
        };
        if (applyResult(match.ratingMembers)) match.SyncSessionMmrChange();
        auto& recap = match.lastSessionRecap;
        if (recap.valid && applyResult(recap.ratingMembers)) {
            recap.totals.SetRating(SessionRating::Fold(recap.ratingMembers, recap.account, true));
            effects.updateSession = recap;
        }
    }
    std::erase_if(effects.fetchMmrQueue, [&](const auto& player) {
        const auto& id = player.first;
        if (m_cacheValid && id == m_cachedAccount &&
            PublishCachedLocalRoster(match, id, m_cachedSession, m_localProfile)) {
            changed = true;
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
        auto* save = effects.provisionalSaveSnapshot ? &*effects.provisionalSaveSnapshot
                     : effects.saveMatch             ? &effects.saveSnapshot
                                                     : nullptr;
        if (save && save->ratingCapture) m_reconciler.SetCapture(refresh.matchGuid, save->ratingCapture);
        auto request = FromRecord(*m_reconciler.GetRecord(refresh.matchGuid));
        request.name = refresh.name;
        m_postMatchRetries.emplace(request.matchGuid, request.retriesRemaining);
        if (provisional && request.sessionGeneration == match.sessionGeneration) {
            const auto& history = PlaylistHistory(match.mmrHistory, request);
            auto result = m_reconciler.EnsureProvisionalPoint(request, request.previousMmr, request.previousMmr,
                                                              request.previousMatches, history.samples, history.initialMmr.value_or(0));
            if (result.applied) {
                MmrPublisher::PublishProvisionalPoint(match, result.publication);
                changed = true;
            }
        }
        const auto* record = m_reconciler.GetRecord(refresh.matchGuid);
        if (save && save->ratingCapture) save->localRating = record->attribution;
        AppendMember(match, record->capture, refresh.primaryId, refresh.matchGuid,
                     refresh.playlist, !record->resultKnown, record->attribution);
        changed = true;
        effects.fetchPostMatch = std::move(request);
    };

    if (const auto& pending = effects.pendingDestroyedMatch; pending && pending->validCompetitiveMatch && admit(*pending)) {
        m_reconciler.EnqueuePendingDestroyedMatch(*pending, match.sessionGeneration);
        registerFetch(*pending, true);
    } else if (const auto& post = effects.postMatchMmrRefresh; post && admit(*post)) {
        m_reconciler.EnqueuePostMatch(post->primaryId, post->matchGuid, post->playlist, post->previousMmr,
                                      post->previousMatches, post->previousMmrIsPlaylistSpecific, post->won,
                                      match.sessionGeneration, post->counterScope,
                                      post->previousRankAtMs, post->endedAtUnixMs);
        registerFetch(*post, post->provisionalImmediately);
    } else if (effects.saveMatch && !effects.resolvedDestroyedMatch && effects.saveSnapshot.validResult) {
        const auto& save = effects.saveSnapshot;
        AppendMember(match, save.ratingCapture, save.myPrimaryId, save.matchGuid,
                     PlaylistMetadata::MmrKey(save.playlistId), false, save.localRating);
        changed = true;
    }
    return changed;
}

bool SessionCore::Reconcile(const PendingPostMatchRecord& record, int fetchedMmr, int fetchedMatches,
                            const RankCounterScope& scope, bool finalPass,
                            const ReducerContext& context, SideEffects& effects) {
    const auto req = FromRecord(record);
    bool confirmed = false;
    m_state.liveMatch->Update([&](MatchState& match) {
        const auto& history = PlaylistHistory(match.mmrHistory, req);
        auto result = m_reconciler.ReconcileTrackerResponse(req, fetchedMmr, fetchedMatches, history.samples,
                                                            match.sessionGeneration, match.myPrimaryId, match.inMatch,
                                                            match.matchFinalized, &history.matches, scope, context.nowUnixMs);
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
        auto& recap = match.lastSessionRecap;
        bool changedRecap = false;
        bool changedLive = false;
        const auto updateMember = [&](std::string_view account, const std::string& guid,
                                      const database::repository::MatchRatingAttribution& facts) {
            const auto update = [&](SessionRating::Member& member) {
                member.attribution = facts;
                if (facts.coverage == database::repository::RatingCoverage::Covered) member.outcomePending = false;
            };
            if (auto* member = RatingMember(match.ratingMembers, account, guid)) {
                update(*member);
                changedLive = true;
            }
            if (recap.valid) {
                if (auto* member = RatingMember(recap.ratingMembers, account, guid)) {
                    update(*member);
                    changedRecap = true;
                }
            }
        };
        for (const auto& update : result.publication.updates)
            updateMember(req.primaryId, update.matchGuid, update.attribution);
        for (const auto& write : result.span) {
            if (write.attribution.coverage != database::repository::RatingCoverage::Covered)
                updateMember(write.account, write.matchGuid, write.attribution);
        }
        if (result.applied)
            MmrPublisher::PublishReconciledPoints(match, result.publication);
        else if (changedLive)
            match.SyncSessionMmrChange();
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
        }
        if (provisional.applied) {
            if (provisional.pendingWrite)
                updateMember(req.primaryId, req.matchGuid, provisional.pendingWrite->attribution);
            MmrPublisher::PublishProvisionalPoint(match, provisional.publication);
            if (provisional.pendingWrite) effects.ratingSpans.push_back({std::move(*provisional.pendingWrite)});
        }
        if (effects.updateSession && recap.valid &&
            effects.updateSession->sessionGeneration == recap.sessionGeneration)
            changedRecap = true;
        if (changedRecap) {
            recap.totals.SetRating(SessionRating::Fold(recap.ratingMembers, recap.account, true));
            effects.updateSession = recap;
        }
        if (!result.span.empty()) effects.ratingSpans.push_back(std::move(result.span));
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
        const bool finalPass = req.retriesRemaining == 0 || (!result.profile && result.fetchedMmr <= 0);
        const bool confirmed = Reconcile(*record, result.fetchedMmr, result.fetchedMatches,
                                         result.counterScope, finalPass, context, effects);
        if (!confirmed && !finalPass && !draining && m_reconciler.GetRecord(req.matchGuid)) {
            attempt->second = req.retriesRemaining - 1;
            effects.retryPostMatch = RetryPostMatch{req, m_rankTimings.stalePostMatchRetryDelay};
        }
    } else if (!m_reconciler.IsCompletedPostMatch(req.matchGuid)) {
        return {};
    }

    if (!effects.retryPostMatch) m_postMatchRetries.erase(attempt);
    if (result.profile && !draining) {
        req.sessionGeneration = req.dispatchSessionGeneration;
        ApplyProfileResult(std::move(req), std::move(*result.profile), context, effects);
    }
    return effects;
}

void SessionCore::ApplyProfileResult(MMRRequest req, NormalizedProfileResult profile, const ReducerContext& context,
                                     SideEffects& effects) {
    const auto snapshot = m_state.liveMatch->GetSnapshot();
    const bool isLocal = req.primaryId == snapshot->myPrimaryId;
    if (req.reason == MMRRequestReason::Roster) {
        for (const auto& pending : m_reconciler.PendingRequestsForPlayer(req.primaryId, req.sessionGeneration)) {
            const auto mmr = profile.playlistMMRs.find(pending.playlist);
            if (mmr == profile.playlistMMRs.end()) continue;
            if (const auto* record = m_reconciler.GetRecord(pending.matchGuid))
                Reconcile(*record, mmr->second, Rating(profile.playlistMatches, pending.playlist, -1),
                          profile.CounterScope(pending.playlist), !m_postMatchRetries.contains(pending.matchGuid), context, effects);
        }
    }

    std::unordered_set<std::string> awaiting;
    for (const auto& pending : m_reconciler.PendingRequestsForPlayer(req.primaryId, (std::numeric_limits<uint64_t>::max)())) {
        awaiting.insert(pending.playlist);
    }
    m_state.liveMatch->Update([&](MatchState& match) {
        PublishFetchedRoster(match, req, profile, context.nowUnixMs);
        MmrPublisher::PublishProfileResult(match, req, profile, awaiting);
    });
    if (isLocal && req.sessionGeneration == snapshot->sessionGeneration && awaiting.empty()) {
        if (profile.totalWins < 0) profile.totalWins = m_localProfile.totalWins;
        profile.receivedAtMs = context.nowUnixMs;
        m_localProfile = std::move(profile);
        m_cachedAccount = std::move(req.primaryId);
        m_cachedSession = req.sessionGeneration;
        m_cacheValid = true;
    }
}
