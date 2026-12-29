#include "core/session/SessionCore.hpp"

#include "core/state/LiveMatchStore.hpp"
#include "core/state/SessionState.hpp"
#include "network/mmr/MmrService.hpp"
#include "core/game/PlaylistMetadata.hpp"

#include <algorithm>
#include <limits>

namespace {
    constexpr int kLeftMatchFollowUps = 10;

    void SelectGraphOwnerForResult(MatchState& match, const std::string& account) {
        if (match.myPrimaryId.empty() && match.PreviousSessionFor(account)) return;
        if (match.myPrimaryId.empty() || match.mmrOwnerPrimaryId.empty())
            match.mmrOwnerPrimaryId = match.myPrimaryId.empty() ? account : match.myPrimaryId;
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
        // A manual reset can start a new session while this match's lookups are in flight.
        const bool fetchedForRoster = req.sessionGeneration == match.sessionGeneration ||
                                      (match.inMatch && req.matchGeneration == match.activeMatchGeneration &&
                                       req.localAccount == match.myPrimaryId);
        const bool isLocalPlayer = req.primaryId == match.myPrimaryId;
        if (req.reason == MMRRequestReason::Roster && fetchedForRoster &&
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
        if (rosterIt != match.roster.end() && (isLocalPlayer || fetchedForRoster)) {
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

    void SeedProfileGraph(MatchState& match, const MMRRequest& req, const NormalizedProfileResult& profile,
                          const std::unordered_set<std::string>& awaiting) {
        if (req.primaryId != match.myPrimaryId || req.sessionGeneration != match.sessionGeneration) return;
        const bool ownerChanged = match.mmrOwnerPrimaryId != req.primaryId;
        match.mmrOwnerPrimaryId = req.primaryId;
        for (const auto& [playlist, mmr] : profile.playlistMMRs) {
            if (mmr <= 0 || playlist == "best" || playlist == "t" || playlist == "casual" || awaiting.contains(playlist))
                continue;
            if (req.reason == MMRRequestReason::PostMatch && playlist == req.playlist) continue;
            const auto gm = match.sessionGamemodes.find(playlist);
            if (gm != match.sessionGamemodes.end() && gm->second.total > 0) continue;
            match.SeedGraphOpening(req.primaryId, playlist, {mmr, GraphOpeningSource::Profile});
        }
        if (ownerChanged) match.SyncSessionMmrChange();
    }

    void PatchPreMatchSnapshot(MatchState& match, const MMRRequest& req, const MmrReconciler& reconciler,
                               const database::repository::RatingSide& post) {
        if (PlaylistMetadata::MmrKey(match.playlistId) != req.playlist ||
            reconciler.IsCompletedPostMatch(match.matchGuid) || reconciler.GetRecord(match.matchGuid)) return;
        const auto snapshot = match.preMatchMmrByGuid.find(match.matchGuid);
        if (snapshot == match.preMatchMmrByGuid.end()) return;
        auto& baseline = snapshot->second;
        const auto matches = baseline.playlistMatches.find(req.playlist);
        const auto fetchedMatches = *post.evidence->count;
        if (matches == baseline.playlistMatches.end() || baseline.source != post.evidence->source ||
            (matches->second != fetchedMatches && matches->second != fetchedMatches - 1)) return;
        const auto bucket = baseline.counterBuckets.find(req.playlist);
        if (bucket == baseline.counterBuckets.end() || std::to_string(bucket->second) != post.evidence->scope) return;
        matches->second = static_cast<int>(fetchedMatches);
        baseline.receivedAtMs = post.evidence->receivedAtMs;
        baseline.playlistMmrs[req.playlist] = *post.mmr;
    }

    SessionRating::Member* RatingMember(std::vector<SessionRating::Member>& members,
                                        std::string_view account, std::string_view guid) {
        const auto it = std::find_if(members.begin(), members.end(), [&](const auto& member) {
            return member.guid == guid && member.account == account;
        });
        return it == members.end() ? nullptr : &*it;
    }

    void RecordProvisionalSlot(MatchState& match, const MMRRequest& req, const MmrReconciler::ProvisionalResult& result) {
        SelectGraphOwnerForResult(match, req.primaryId);
        match.RecordGraphSlot(req.primaryId, req.playlist, req.matchGuid, result.openingMmr,
                              MatchState::GraphProvisional{result.capturedCount, result.unresolvedMmr});
    }

    void AppendMember(MatchState& match, const std::optional<MatchRatingCapture>& capture,
                      std::string account, std::string guid, std::string key,
                      bool pending, std::optional<database::repository::MatchRatingAttribution> rating) {
        if (key.empty() || account.empty()) return;
        const auto order = capture ? capture->order : match.ratingMembers.empty() ? 1
                                                                                  : match.ratingMembers.back().order + 1;
        const auto compareOrder = [](const auto& member, int64_t n) { return member.order < n; };
        auto it = std::lower_bound(match.ratingMembers.begin(), match.ratingMembers.end(), order, compareOrder);
        for (; it != match.ratingMembers.end() && it->order == order; ++it) {
            if (it->guid == guid && it->account == account && it->key == key) return;
        }
        match.ratingMembers.insert(it, {order, std::move(account), std::move(guid), std::move(key), pending, std::move(rating)});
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

bool SessionCore::AwaitsQuickReply(const std::string& matchGuid) const {
    const auto poll = m_postMatchPolls.find(matchGuid);
    return poll != m_postMatchPolls.end() && poll->second.followUps == 0;
}

SideEffects SessionCore::PrepareEffects(SideEffects effects) {
    auto& live = *m_state.liveMatch;
    if (PrepareEffects(live.m_state, effects)) live.PublishSnapshot();
    return effects;
}

bool SessionCore::PrepareEffects(MatchState& match, SideEffects& effects) {
    bool changed = false;
    if (effects.closeSessionIfInactiveAtUnix) {
        if (match.CloseIdleSession(*effects.closeSessionIfInactiveAtUnix, &effects.additionalSessionSaves))
            effects.persistSession = match.lastSessionRecap;
        changed = effects.persistSession.has_value() || !effects.additionalSessionSaves.empty();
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
        auto* recap = match.PreviousSessionFor(resolved->account);
        if (recap && applyResult(recap->ratingMembers) && recap->valid) {
            recap->totals.SetRating(SessionRating::Fold(recap->ratingMembers, recap->account, true));
            effects.updateSession = *recap;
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
        return std::any_of(pending.begin(), pending.end(), [&](const auto& guid) { return AwaitsQuickReply(guid); });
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
        m_postMatchPolls.emplace(request.matchGuid, PostMatchPoll{.retriesRemaining = request.retriesRemaining});
        const auto* record = m_reconciler.GetRecord(refresh.matchGuid);
        AppendMember(match, record->capture, refresh.primaryId, refresh.matchGuid,
                     refresh.playlist, !record->resultKnown, record->attribution);
        if (provisional && request.sessionGeneration == match.sessionGeneration &&
            !match.HasGraphSlot(request.primaryId, request.playlist, request.matchGuid)) {
            std::array<float, MatchState::GraphTailCapacity> buffer;
            const auto tail = match.VisibleGraphTail(request.primaryId, request.playlist, buffer);
            auto result = m_reconciler.EnsureProvisionalPoint(request, request.previousMmr, request.previousMmr,
                                                              tail, match.GraphOpeningMmr(request.primaryId, request.playlist));
            if (result.applied) {
                if (result.attribution)
                    RatingMember(match.ratingMembers, request.primaryId, request.matchGuid)->attribution = std::move(result.attribution);
                RecordProvisionalSlot(match, request, result);
            }
        }
        if (save && save->ratingCapture) save->localRating = record->attribution;
        match.SyncSessionMmrChange();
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
        match.SyncSessionMmrChange();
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
        std::array<float, MatchState::GraphTailCapacity> buffer;
        const auto tail = match.VisibleGraphTail(req.primaryId, req.playlist, buffer);
        const auto rawRating = [&](std::string_view guid) {
            return match.PublishedGraphRating(req.primaryId, req.playlist, guid);
        };
        auto result = m_reconciler.ReconcileTrackerResponse(req, fetchedMmr, fetchedMatches, tail,
                                                            match.sessionGeneration, match.myPrimaryId, match.inMatch,
                                                            match.matchFinalized, rawRating, scope, context.nowUnixMs);
        confirmed = result.requestConfirmed;
        MmrReconciler::ProvisionalResult provisional;
        if (!confirmed && finalPass && req.sessionGeneration == match.sessionGeneration &&
            !match.HasGraphSlot(req.primaryId, req.playlist, req.matchGuid)) {
            int baseline = req.previousMmr;
            if (baseline <= 0) {
                const auto player = match.roster.find(req.primaryId);
                if (player != match.roster.end()) baseline = Rating(player->second.playlists, req.playlist, 0);
            }
            provisional = m_reconciler.EnsureProvisionalPoint(req, baseline, fetchedMmr, tail,
                                                              match.GraphOpeningMmr(req.primaryId, req.playlist));
        }
        auto* recap = match.PreviousSessionFor(req.primaryId);
        bool changedRecap = false;
        bool changedLive = false;
        const auto updateMember = [&](std::string_view account, const std::string& guid,
                                      const database::repository::MatchRatingAttribution& facts, bool confirmed = false) {
            const auto update = [&](SessionRating::Member& member) {
                member.attribution = facts;
                if (confirmed || facts.coverage == database::repository::RatingCoverage::Covered) member.outcomePending = false;
            };
            if (auto* member = RatingMember(match.ratingMembers, account, guid)) {
                update(*member);
                changedLive = true;
            }
            if (recap) {
                if (auto* member = RatingMember(recap->ratingMembers, account, guid)) {
                    update(*member);
                    changedRecap = true;
                }
            }
        };
        for (const auto& update : result.updates)
            updateMember(req.primaryId, update.matchGuid, update.attribution);
        for (const auto& write : result.span) {
            if (write.attribution.coverage != database::repository::RatingCoverage::Covered)
                updateMember(write.account, write.matchGuid, write.attribution, write.confirmedWin.has_value());
        }
        if (result.applied) {
            SelectGraphOwnerForResult(match, req.primaryId);
            match.EnsureGraphKey(req.primaryId, req.playlist);
            for (const auto& update : result.updates) {
                if (update.sessionGeneration == match.sessionGeneration)
                    match.RecordGraphSlot(req.primaryId, req.playlist, update.matchGuid, update.openingMmr);
            }
            if (result.currentSessionSeedMmr > 0 &&
                std::none_of(match.ratingMembers.begin(), match.ratingMembers.end(), [&](const auto& member) {
                    return member.account == req.primaryId && member.key == req.playlist;
                })) {
                match.SeedGraphOpening(req.primaryId, req.playlist, {result.currentSessionSeedMmr, GraphOpeningSource::PreviousSession});
            }
            if (result.shouldUpdatePreMatchSnapshot)
                PatchPreMatchSnapshot(match, req, m_reconciler, result.updates.back().attribution.post);
            if (req.primaryId == match.myPrimaryId) match.SyncSessionMmrChange();
        } else if (changedLive) {
            match.SyncSessionMmrChange();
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
        }
        if (provisional.applied) {
            if (provisional.pendingWrite)
                updateMember(req.primaryId, req.matchGuid, provisional.pendingWrite->attribution);
            else if (provisional.attribution)
                RatingMember(match.ratingMembers, req.primaryId, req.matchGuid)->attribution = std::move(provisional.attribution);
            RecordProvisionalSlot(match, req, provisional);
            if (req.primaryId == match.myPrimaryId) match.SyncSessionMmrChange();
            if (provisional.pendingWrite) effects.ratingSpans.push_back({std::move(*provisional.pendingWrite)});
        }
        if (recap && recap->valid && (changedRecap || (effects.updateSession && effects.updateSession->sessionGeneration == recap->sessionGeneration))) {
            recap->totals.SetRating(SessionRating::Fold(recap->ratingMembers, recap->account, true));
            effects.updateSession = *recap;
        }
        if (!result.span.empty()) effects.ratingSpans.push_back(std::move(result.span));
    });
    return confirmed;
}

SideEffects SessionCore::ApplyPostMatchResult(PostMatchResult result, const ReducerContext& context, bool draining) {
    auto& req = result.request;
    const auto poll = m_postMatchPolls.find(req.matchGuid);
    if (poll == m_postMatchPolls.end() || req.retriesRemaining > poll->second.retriesRemaining) return {};

    SideEffects effects;
    const auto record = m_reconciler.GetRecord(req.matchGuid);
    if (record) {
        if (record->primaryId != req.primaryId || record->playlist != req.playlist ||
            record->sessionGeneration != req.sessionGeneration) return {};
        const bool finalPass = req.retriesRemaining == 0 || (!result.profile && result.fetchedMmr <= 0);
        const bool confirmed = Reconcile(*record, result.fetchedMmr, result.fetchedMatches,
                                         result.counterScope, finalPass, context, effects);
        const auto* open = confirmed || draining ? nullptr : m_reconciler.GetRecord(req.matchGuid);
        if (open && !finalPass) {
            poll->second.retriesRemaining = req.retriesRemaining - 1;
            effects.retryPostMatch = RetryPostMatch{req, m_rankTimings.stalePostMatchRetryDelay};
        } else if (open && open->destroyedMatch && !open->resultKnown && poll->second.followUps < kLeftMatchFollowUps) {
            // The match plays on without the player, so its rating can arrive minutes after they leave.
            ++poll->second.followUps;
            poll->second.retriesRemaining = 0;
            req.retriesRemaining = 1;
            effects.retryPostMatch = RetryPostMatch{req, m_rankTimings.leftMatchPollDelay};
        }
    } else if (!m_reconciler.IsCompletedPostMatch(req.matchGuid)) {
        return {};
    }

    if (!effects.retryPostMatch) m_postMatchPolls.erase(poll);
    if (result.profile && !draining) {
        req.sessionGeneration = req.dispatchSessionGeneration;
        ApplyProfileResult(std::move(req), std::move(*result.profile), context, effects);
    }
    return effects;
}

void SessionCore::ApplyProfileResult(MMRRequest req, NormalizedProfileResult profile, const ReducerContext& context,
                                     SideEffects& effects) {
    if (req.sessionGeneration < m_historyFloor) return;
    const auto snapshot = m_state.liveMatch->GetSnapshot();
    const bool isLocal = req.primaryId == snapshot->myPrimaryId;
    if (req.reason == MMRRequestReason::Roster) {
        for (const auto& pending : m_reconciler.PendingRequestsForPlayer(req.primaryId, req.sessionGeneration)) {
            const auto mmr = profile.playlistMMRs.find(pending.playlist);
            if (mmr == profile.playlistMMRs.end()) continue;
            if (const auto* record = m_reconciler.GetRecord(pending.matchGuid))
                Reconcile(*record, mmr->second, Rating(profile.playlistMatches, pending.playlist, -1),
                          profile.CounterScope(pending.playlist), !AwaitsQuickReply(pending.matchGuid), context, effects);
        }
    }

    std::unordered_set<std::string> awaiting;
    for (const auto& pending : m_reconciler.PendingRequestsForPlayer(req.primaryId, (std::numeric_limits<uint64_t>::max)())) {
        awaiting.insert(pending.playlist);
    }
    m_state.liveMatch->Update([&](MatchState& match) {
        PublishFetchedRoster(match, req, profile, context.nowUnixMs);
        SeedProfileGraph(match, req, profile, awaiting);
    });
    if (isLocal && req.sessionGeneration == snapshot->sessionGeneration && awaiting.empty()) {
        if (profile.totalWins < 0 && m_cachedAccount == req.primaryId) profile.totalWins = m_localProfile.totalWins;
        profile.receivedAtMs = context.nowUnixMs;
        m_localProfile = std::move(profile);
        m_cachedAccount = std::move(req.primaryId);
        m_cachedSession = req.sessionGeneration;
        m_cacheValid = true;
    }
}
