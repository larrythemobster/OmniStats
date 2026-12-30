#include "core/session/SessionCore.hpp"

#include "core/accounts/TrackedAccounts.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "core/state/SessionState.hpp"
#include "network/mmr/MmrService.hpp"
#include "core/game/PlaylistMetadata.hpp"

#include <algorithm>
#include <limits>
#include <utility>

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
                .sessionGeneration = record.sessionGeneration,
                .previousServerObservationMs = record.counterScope.source == "ServerA"
                                                   ? std::optional{record.preReceivedAtMs}
                                                   : std::nullopt};
    }

    int Rating(const std::map<std::string, int>& ratings, const std::string& playlist, int missing) {
        const auto it = ratings.find(playlist);
        return it != ratings.end() ? it->second : missing;
    }

    bool OutdatedServerProfile(const NormalizedProfileResult& profile, const std::string& primaryId,
                               const ActiveMatchState& match, const NormalizedProfileResult* cached) {
        if (profile.rankVerificationSource != "ServerA") return false;
        if (profile.observedAtUnixMs < 0 || profile.observedAtUnixMs > profile.receivedAtMs) return true;
        if (cached && cached->rankVerificationSource == "ServerA" &&
            profile.observedAtUnixMs < cached->observedAtUnixMs) return true;

        const auto it = match.roster.find(primaryId);
        if (it == match.roster.end() || it->second.rankVerificationSource != "ServerA") return false;
        const auto& player = it->second;
        if (!player.rankUsesReceiptTime || !profile.UsesServerReceipt())
            return profile.observedAtUnixMs < player.rankReceivedAtMs;
        if (profile.receivedAtMs < player.rankReceivedAtMs) return true;
        for (const auto& [key, bucket] : profile.counterBuckets) {
            if (bucket < 0 || Rating(player.rankCounterBuckets, key, -1) != bucket) continue;
            const int count = Rating(profile.playlistMatches, key, -1);
            if (count >= 0 && count < Rating(player.playlistMatches, key, -1)) return true;
        }
        return false;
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
        player.rankReceivedAtMs = profile.EvidenceTimeMs();
        player.rankUsesReceiptTime = profile.UsesServerReceipt();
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
                                                                     .playlistMmrs = playlists, .playlistMatches = profile.playlistMatches, .counterBuckets = profile.counterBuckets, .source = profile.rankVerificationSource, .receivedAtMs = profile.EvidenceTimeMs()});
            }
        }
        return true;
    }

    void PublishFetchedRoster(MatchState& match, const MMRRequest& req, const NormalizedProfileResult& profile) {
        const auto receivedAtMs = profile.EvidenceTimeMs();
        // A manual reset can start a new session while this match's lookups are in flight.
        const bool fetchedForRoster = req.sessionGeneration == match.sessionGeneration ||
                                      (match.inMatch && req.matchGeneration == match.activeMatchGeneration &&
                                       req.localAccount == match.myPrimaryId);
        const bool isLocalPlayer = req.primaryId == match.myPrimaryId;
        if (req.reason == MMRRequestReason::Roster && fetchedForRoster && receivedAtMs > 0 &&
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
            player.rankUsesReceiptTime = profile.UsesServerReceipt();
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
            (baseline.source == "ServerA" && baseline.receivedAtMs > post.evidence->receivedAtMs) ||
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

void SessionCore::ResumeRatingWork(std::vector<RestorableRatingMatch> matches) {
    for (auto& match : matches) {
        auto& account = m_restoredAccounts[match.match.account];
        if (account.name.empty()) account.name = std::move(match.name);
        m_reconciler.Restore(std::move(match));
    }
    auto& live = *m_state.liveMatch;
    if (UpdatePendingRankChecks(live.m_state)) live.PublishSnapshot(false);
}

void SessionCore::RequestRestoredRatings(MmrService* service) {
    auto requests = std::exchange(m_restoredAccounts, {});
    const auto provider = service ? service->CurrentRankProvider() : RankProvider::Unavailable;
    if (provider == RankProvider::Unavailable || requests.empty()) return;

    // Replaying a saved observation may have settled the whole queue or advanced its opening.
    m_reconciler.ForEachPendingPlaylist([&](const auto& first, const auto& guids) {
        auto request = requests.find(first.primaryId);
        if (request == requests.end()) return;
        for (const auto& guid : guids) {
            const auto& record = *m_reconciler.GetRecord(guid);
            if (!record.HasCounterOrigin()) continue;
            const bool server = record.counterScope.source == "ServerA";
            if (server ? provider == RankProvider::Tracker : provider == RankProvider::OmniStatsApi) continue;
            const auto& pre = record.attribution.pre;
            const auto observed = server ? (pre.evidence ? pre.evidence->receivedAtMs : record.preReceivedAtMs) : 0;
            auto& latest = request->second.observedMs;
            latest = (std::max)(latest, observed);
        }
    });
    for (const auto& [account, request] : requests) {
        if (request.observedMs < 0) continue;
        m_pendingRosterChecks.insert(account);
        service->Enqueue(account, request.name, request.observedMs);
    }
    auto& live = *m_state.liveMatch;
    if (UpdatePendingRankChecks(live.m_state)) live.PublishSnapshot(false);
}

bool SessionCore::UpdatePendingRankChecks(MatchState& match) const {
    std::vector<PendingRankStatusEntry> next;
    m_reconciler.ForEachResolvablePendingOutcome([&](const auto& record, const RankCounterScope& origin) {
        const bool enabled = !m_configRevision || (origin.source == "ServerA"
                                                       ? m_settings.custom_api_enabled && m_settings.has_account_refresh_token
                                                       : m_settings.enable_mmr_tracking);
        const bool checking = enabled && (m_postMatchPolls.contains(record.matchGuid) ||
                                          m_pendingRosterChecks.contains(record.primaryId));
        next.push_back({record.primaryId, record.matchGuid, checking ? PendingRankCheck::Checking : PendingRankCheck::Waiting});
    });
    if (next.empty()) {
        if (!match.pendingRankChecks) return false;
        match.pendingRankChecks.reset();
    } else {
        if (match.pendingRankChecks && *match.pendingRankChecks == next) return false;
        match.pendingRankChecks = std::make_shared<const std::vector<PendingRankStatusEntry>>(std::move(next));
    }
    return true;
}

std::chrono::milliseconds SessionCore::ServerRetryDelay(const MMRRequest& req, int64_t observedMs, int64_t nowMs) const {
    if (observedMs <= 0) return m_rankTimings.apiObservationTtl;
    if (req.previousServerObservationMs)
        observedMs = (std::max)(observedMs, *req.previousServerObservationMs);
    if (req.primaryId == m_cachedAccount && m_localProfile.rankVerificationSource == "ServerA")
        observedMs = (std::max)(observedMs, m_localProfile.observedAtUnixMs);
    const auto& roster = m_state.liveMatch->m_state.roster;
    const auto player = roster.find(req.primaryId);
    if (player != roster.end() && player->second.rankVerificationSource == "ServerA")
        observedMs = (std::max)(observedMs, player->second.rankReceivedAtMs);
    return (std::max)(m_rankTimings.stalePostMatchRetryDelay, m_rankTimings.ApiCacheRemaining(observedMs, nowMs));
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
        if (std::any_of(pending.begin(), pending.end(), [&](const auto& guid) { return AwaitsQuickReply(guid); }))
            return true;
        if (!pending.empty() && m_pendingRosterChecks.insert(id).second)
            changed |= UpdatePendingRankChecks(match);
        return false;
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
        // The client can close before the first rank reply. Keep a replaceable estimate in the original save.
        const bool estimateOnSave = save && save->ratingCapture && save->localMmrNeedsReconciliation &&
                                    record->resultKnown && record->attribution.pre.mmr &&
                                    PlaylistMetadata::IsRankedMode(request.playlist);
        if ((provisional || estimateOnSave) && request.sessionGeneration == match.sessionGeneration &&
            !match.HasGraphSlot(request.primaryId, request.playlist, request.matchGuid)) {
            std::array<float, MatchState::GraphTailCapacity> buffer;
            const auto tail = match.VisibleGraphTail(request.primaryId, request.playlist, buffer);
            auto result = m_reconciler.EnsureProvisionalPoint(request, request.previousMmr, request.previousMmr,
                                                              tail, match.GraphOpeningMmr(request.primaryId, request.playlist));
            if (result.applied) {
                if (result.attribution)
                    RatingMember(match.ratingMembers, request.primaryId, request.matchGuid)->attribution = std::move(result.attribution);
                if (provisional) RecordProvisionalSlot(match, request, result);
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
    if (effects.pendingDestroyedMatch || effects.resolvedDestroyedMatch)
        changed |= UpdatePendingRankChecks(match);
    return changed;
}

SideEffects SessionCore::ApplyTrackedRank(const std::string& primaryId, const NormalizedProfileResult& profile,
                                          const ReducerContext& context) {
    SideEffects effects;
    if (primaryId.empty() || profile.receivedAtMs <= 0 || profile.receivedAtMs > context.nowUnixMs ||
        profile.EvidenceTimeMs() <= 0 ||
        (profile.rankVerificationSource != "ServerA" && profile.rankVerificationSource != "Tracker")) return effects;

    // Reconciliation removes queue entries. Resolve owners first and don't spend one count on two aliases.
    std::map<std::string_view, const PendingPostMatchRecord*> candidates;
    m_reconciler.ForEachPendingPlaylist([&](const auto& first, const auto&) {
        const auto rating = profile.playlistMMRs.find(first.playlist);
        if (rating == profile.playlistMMRs.end() || rating->second <= 0 ||
            !TrackedAccounts::IsSupportedPlaylistKey(first.playlist) ||
            TrackedAccounts::CanonicalRatingOwner(first.primaryId) != primaryId) return;
        auto [it, unique] = candidates.emplace(rating->first, &first);
        if (!unique) it->second = nullptr;
    });

    for (const auto& [key, record] : candidates) {
        if (!record) continue;
        const auto& owner = record->primaryId;
        const auto scope = profile.CounterScope(record->playlist);
        const auto count = Rating(profile.playlistMatches, record->playlist, -1);
        if (!record->HasCounterOrigin() || record->counterScope != scope || count <= record->preMatchMatchesPlayed ||
            profile.EvidenceTimeMs() <= record->endedAtUnixMs) continue;
        const auto* cached = owner == m_cachedAccount ? &m_localProfile : nullptr;
        const auto& live = m_state.liveMatch->m_state;
        if (OutdatedServerProfile(profile, owner, live, cached)) continue;
        if (scope.source == "Tracker") {
            if (cached && cached->rankVerificationSource == scope.source && cached->receivedAtMs > profile.receivedAtMs)
                continue;
            const auto player = live.roster.find(owner);
            if (player != live.roster.end() && player->second.rankVerificationSource == scope.source &&
                player->second.rankReceivedAtMs > profile.receivedAtMs) continue;
        }
        Reconcile(*record, profile.playlistMMRs.at(record->playlist), count, scope, &profile,
                  RankPass::Tracked, context, effects);
    }
    return effects;
}

bool SessionCore::Reconcile(const PendingPostMatchRecord& record, int fetchedMmr, int fetchedMatches,
                            const RankCounterScope& scope, const NormalizedProfileResult* profile, RankPass pass,
                            const ReducerContext& context, SideEffects& effects) {
    auto req = FromRecord(record);
    if (pass == RankPass::Tracked) req.reason = MMRRequestReason::TrackedAccount;
    const bool receiptOnly = profile && profile->UsesServerReceipt();
    auto evidenceMs = profile ? profile->EvidenceTimeMs() : scope.source == "ServerA" ? 0
                                                                                      : context.nowUnixMs;
    if (receiptOnly && (evidenceMs <= record.endedAtUnixMs ||
                        (record.HasCounterOrigin() &&
                         (scope != record.counterScope || fetchedMatches <= record.preMatchMatchesPlayed))))
        evidenceMs = 0;
    bool confirmed = false;
    const auto apply = [&](MatchState& match) {
        std::array<float, MatchState::GraphTailCapacity> buffer;
        const auto tail = match.VisibleGraphTail(req.primaryId, req.playlist, buffer);
        const auto rawRating = [&](std::string_view guid) {
            return match.PublishedGraphRating(req.primaryId, req.playlist, guid);
        };
        auto result = m_reconciler.ReconcileTrackerResponse(req, fetchedMmr, fetchedMatches, tail,
                                                            match.sessionGeneration, match.myPrimaryId, match.inMatch,
                                                            match.matchFinalized, rawRating, scope, evidenceMs, true, true,
                                                            receiptOnly ? m_rankTimings.apiObservationTtl.count() : 0);
        confirmed = result.requestConfirmed;
        MmrReconciler::ProvisionalResult provisional;
        if (!confirmed && pass == RankPass::Final && req.sessionGeneration == match.sessionGeneration &&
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
        for (const auto& update : result.updates) {
            if (pass == RankPass::Tracked) m_postMatchPolls.erase(update.matchGuid);
            updateMember(req.primaryId, update.matchGuid, update.attribution);
        }
        for (const auto& write : result.span) {
            if (write.attribution.coverage != database::repository::RatingCoverage::Covered)
                updateMember(write.account, write.matchGuid, write.attribution, write.confirmedWin.has_value());
        }
        if (result.applied && pass == RankPass::Tracked) {
            if (m_cachedAccount == req.primaryId) m_cacheValid = false;
            UpdatePendingRankChecks(match);
        }
        if (result.applied && (pass != RankPass::Tracked || changedLive || changedRecap)) {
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
            if (provisional.pendingWrite) {
                // Covering a prefix can reopen this same match before its estimate is ready.
                const auto reopened = std::ranges::find(result.span, req.matchGuid, &MatchRatingWrite::matchGuid);
                if (reopened != result.span.end())
                    *reopened = std::move(*provisional.pendingWrite);
                else
                    effects.ratingSpans.emplace_back().push_back(std::move(*provisional.pendingWrite));
            }
        }
        if (recap && recap->valid && (changedRecap || (effects.updateSession && effects.updateSession->sessionGeneration == recap->sessionGeneration))) {
            recap->totals.SetRating(SessionRating::Fold(recap->ratingMembers, recap->account, true));
            effects.updateSession = *recap;
        }
        if (!result.span.empty()) effects.ratingSpans.push_back(std::move(result.span));
    };
    auto& live = *m_state.liveMatch;
    if (pass == RankPass::Tracked) {
        apply(live.m_state);
        if (confirmed) live.PublishSnapshot(false);
    } else {
        live.Update(apply);
    }
    return confirmed;
}

SideEffects SessionCore::ApplyPostMatchResult(PostMatchResult result, const ReducerContext& context, bool draining) {
    auto& req = result.request;
    const auto poll = m_postMatchPolls.find(req.matchGuid);
    if (poll == m_postMatchPolls.end() || req.retriesRemaining > poll->second.retriesRemaining) return {};

    SideEffects effects;
    const bool server = result.counterScope.source == "ServerA" ||
                        (result.profile && result.profile->rankVerificationSource == "ServerA");
    const auto observed = result.profile ? result.profile->observedAtUnixMs : 0;
    if (result.profile) {
        result.profile->receivedAtMs = context.nowUnixMs;
        if (OutdatedServerProfile(*result.profile, req.primaryId, m_state.liveMatch->m_state,
                                  req.primaryId == m_cachedAccount ? &m_localProfile : nullptr))
            result.profile.reset();
    }
    const auto record = m_reconciler.GetRecord(req.matchGuid);
    if (record) {
        if (record->primaryId != req.primaryId || record->playlist != req.playlist ||
            record->sessionGeneration != req.sessionGeneration) return {};
        const bool finalPass = req.retriesRemaining == 0 || (!result.profile && result.fetchedMmr <= 0);
        const bool confirmed = Reconcile(*record, server && !result.profile ? 0 : result.fetchedMmr, result.fetchedMatches,
                                         result.counterScope, result.profile ? &*result.profile : nullptr,
                                         finalPass ? RankPass::Final : RankPass::Poll, context, effects);
        const auto* open = confirmed || draining ? nullptr : m_reconciler.GetRecord(req.matchGuid);
        if (open) {
            const auto delay = server ? ServerRetryDelay(req, observed, context.nowUnixMs)
                                      : m_rankTimings.stalePostMatchRetryDelay;
            const auto elapsed = std::chrono::milliseconds((std::max)(int64_t{0}, context.nowUnixMs - open->endedAtUnixMs));
            const auto remaining = m_rankTimings.leftMatchPollDelay * kLeftMatchFollowUps - elapsed;
            const bool pending = open->destroyedMatch && !open->resultKnown;
            if (!finalPass && (!pending || delay <= remaining)) {
                poll->second.retriesRemaining = req.retriesRemaining - 1;
                effects.retryPostMatch = RetryPostMatch{req, delay};
            } else if (pending && poll->second.followUps < kLeftMatchFollowUps && remaining >= delay) {
                ++poll->second.followUps;
                poll->second.retriesRemaining = 0;
                req.retriesRemaining = 1;
                effects.retryPostMatch = RetryPostMatch{req, (std::min)(remaining, m_rankTimings.leftMatchPollDelay)};
            }
        }
    } else if (!m_reconciler.IsCompletedPostMatch(req.matchGuid)) {
        return {};
    }

    if (!effects.retryPostMatch) m_postMatchPolls.erase(poll);
    if (result.profile && !draining) {
        req.sessionGeneration = req.dispatchSessionGeneration;
        ApplyProfileResult(std::move(req), std::move(*result.profile), context, effects);
    } else {
        auto& live = *m_state.liveMatch;
        if (UpdatePendingRankChecks(live.m_state)) live.PublishSnapshot(false);
    }
    return effects;
}

void SessionCore::ApplyProfileResult(MMRRequest req, NormalizedProfileResult profile, const ReducerContext& context,
                                     SideEffects& effects) {
    if (req.sessionGeneration < m_historyFloor) return;
    const auto snapshot = m_state.liveMatch->GetSnapshot();
    const bool isLocal = req.primaryId == snapshot->myPrimaryId;
    const bool server = profile.rankVerificationSource == "ServerA";
    bool updateChecks = req.reason == MMRRequestReason::PostMatch;
    bool outdated = false;
    if (req.reason == MMRRequestReason::Roster) {
        profile.receivedAtMs = context.nowUnixMs;
        outdated = OutdatedServerProfile(profile, req.primaryId, *snapshot,
                                         req.primaryId == m_cachedAccount ? &m_localProfile : nullptr);
        updateChecks = m_pendingRosterChecks.erase(req.primaryId) != 0;
        for (const auto& pending : m_reconciler.PendingRequestsForPlayer(req.primaryId, req.sessionGeneration)) {
            const auto mmr = profile.playlistMMRs.find(pending.playlist);
            if (mmr == profile.playlistMMRs.end()) continue;
            if (const auto* record = m_reconciler.GetRecord(pending.matchGuid); record && !outdated) {
                Reconcile(*record, mmr->second, Rating(profile.playlistMatches, pending.playlist, -1),
                          profile.CounterScope(pending.playlist), &profile,
                          AwaitsQuickReply(pending.matchGuid) ? RankPass::Poll : RankPass::Final, context, effects);
                updateChecks = true;
            }
        }
    }

    std::unordered_set<std::string> awaiting;
    for (const auto& pending : m_reconciler.PendingRequestsForPlayer(req.primaryId, (std::numeric_limits<uint64_t>::max)())) {
        awaiting.insert(pending.playlist);
        if (req.reason != MMRRequestReason::Roster || !server || req.retriesRemaining <= 0 ||
            effects.retryRoster || m_postMatchPolls.contains(pending.matchGuid)) continue;
        const auto* record = m_reconciler.GetRecord(pending.matchGuid);
        if (!record->HasCounterOrigin() || record->counterScope.source != "ServerA") continue;
        auto& retry = effects.retryRoster.emplace(req);
        --retry.retriesRemaining;
        retry.previousServerObservationMs = record->preReceivedAtMs;
        retry.notBefore = std::chrono::steady_clock::time_point{std::chrono::milliseconds(context.nowMs)} +
                          ServerRetryDelay(retry, profile.observedAtUnixMs, context.nowUnixMs);
        m_pendingRosterChecks.insert(req.primaryId);
        updateChecks = true;
    }
    m_state.liveMatch->Update([&](MatchState& match) {
        if (updateChecks) UpdatePendingRankChecks(match);
        if (outdated) return;
        PublishFetchedRoster(match, req, profile);
        SeedProfileGraph(match, req, profile, awaiting);
    });
    if (!outdated && isLocal && req.sessionGeneration == snapshot->sessionGeneration && awaiting.empty()) {
        if (profile.totalWins < 0 && m_cachedAccount == req.primaryId) profile.totalWins = m_localProfile.totalWins;
        m_localProfile = std::move(profile);
        m_cachedAccount = std::move(req.primaryId);
        m_cachedSession = req.sessionGeneration;
        m_cacheValid = m_localProfile.EvidenceTimeMs() > 0;
    }
}
