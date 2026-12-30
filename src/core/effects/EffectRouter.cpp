#include "core/effects/EffectRouter.hpp"

#include "core/config/Config.hpp"
#include "database/DatabaseManager.hpp"
#include "network/DiscordManager.hpp"
#include "network/mmr/MmrService.hpp"
#include "core/accounts/AccountManager.hpp"
#include "core/session/SessionCore.hpp"
#include "core/state/SessionState.hpp"
#include "core/state/LiveMatchStore.hpp"
#include <algorithm>
#include <mutex>

#include <utility>

namespace {
    using Clock = std::chrono::steady_clock;

    class EffectTimer {
      public:
        EffectTimer(EffectRouter::Timings* timings, EffectRouter::Effect effect)
            : m_timer(timings ? &(*timings)[effect] : nullptr), m_started(m_timer ? Clock::now() : Clock::time_point{}) {}
        ~EffectTimer() {
            if (m_timer) m_timer->Add(Clock::now() - m_started);
        }

      private:
        WorkTimer* m_timer;
        Clock::time_point m_started;
    };
}

database::HistoryOverlayInput HistoryOverlayInputFromEffects(const SideEffects& effects) {
    database::HistoryOverlayInput input;
    const auto capture = [&](const MatchSaveSnapshot& match) {
        input.captures.push_back({match.matchGuid, match.myPrimaryId, match.endedAtUnixMs, match.playlistId, match.validResult, match.myTeam, match.winnerTeam, {match.score[0], match.score[1]}, match.resultPending, match.localRating});
    };
    if (effects.provisionalSaveSnapshot) capture(*effects.provisionalSaveSnapshot);
    if (effects.saveMatch) capture(effects.saveSnapshot);
    for (const auto& match : effects.additionalMatchSaves)
        capture(match);
    if (effects.resolvedDestroyedMatch && (!effects.saveMatch || !effects.saveSnapshot.validResult)) {
        const auto& resolved = *effects.resolvedDestroyedMatch;
        input.voided.emplace(resolved.account, resolved.matchGuid, resolved.endedAtUnixMs);
    }
    for (const auto& span : effects.ratingSpans)
        for (const auto& write : span)
            input.ratings.push_back({write.account, write.matchGuid, write.attribution, write.endedAtUnixMs,
                                     write.confirmedWin, write.outcome});
    return input;
}

void EffectRouter::Route(SideEffects&& effects,
                         const std::shared_ptr<DatabaseManager>& dbManager,
                         const std::shared_ptr<DiscordManager>& discordManager,
                         const std::shared_ptr<MmrService>& mmrFetcher,
                         const std::shared_ptr<AccountManagerService>& accountManager,
                         const std::shared_ptr<SessionState>& sessionState,
                         bool draining,
                         Timings* timings) {
    if (effects.persistLocalPrimaryId) {
        const EffectTimer timer(timings, PersistIdentity);
        Config::Update([&id = *effects.persistLocalPrimaryId, clear = effects.clearKnownPrimaryIds](ConfigData& c) {
            c.last_primary_id = id;
            if (clear)
                c.known_primary_ids.clear();
            else if (!id.empty() && std::find(c.known_primary_ids.begin(), c.known_primary_ids.end(), id) == c.known_primary_ids.end())
                c.known_primary_ids.push_back(id);
        });
        if (dbManager && !draining) dbManager->AccountStatsModel().Invalidate(*effects.persistLocalPrimaryId);
    }

    if (effects.confirmedLocalAccount && accountManager) {
        const EffectTimer timer(timings, ObserveAccount);
        accountManager->ObserveLocalAccount(effects.confirmedLocalAccount->primaryId,
                                            effects.confirmedLocalAccount->name);
    }
    if (!draining && effects.pushDiscord && discordManager) {
        const EffectTimer timer(timings, Discord);
        discordManager->PushPresenceUpdate(effects.discordSnapshot);
    }
    if (!draining && mmrFetcher && !effects.fetchMmrQueue.empty()) {
        const EffectTimer timer(timings, FetchRanks);
        for (const auto& [pid, name] : effects.fetchMmrQueue)
            mmrFetcher->Enqueue(pid, name);
    }
    if (dbManager) dbManager->AcceptHistoryEffects(HistoryOverlayInputFromEffects(effects));
    if (!effects.persistSession && !effects.additionalSessionSaves.empty()) {
        effects.persistSession = std::move(effects.additionalSessionSaves.back());
        effects.additionalSessionSaves.pop_back();
    }
    if (dbManager && (effects.persistSession || effects.saveMatch || effects.provisionalSaveSnapshot ||
                      !effects.additionalMatchSaves.empty() || effects.updateSession || !effects.ratingSpans.empty())) {
        const auto live = sessionState && sessionState->liveMatch ? sessionState->liveMatch->GetSnapshot() : nullptr;
        const auto prepareSession = [&](SessionRecap& recap) {
            auto context = CaptureSessionBackfill(live.get());
            if (recap.account.empty() && recap.mmrOwnerPrimaryId.empty()) recap.account = context.preferredAccount;
            return context;
        };
        if (effects.persistSession) {
            const EffectTimer timer(timings, SaveSession);
            auto backfill = prepareSession(*effects.persistSession);
            dbManager->AsyncSaveSession(std::move(*effects.persistSession), std::move(backfill),
                                        std::move(effects.additionalSessionSaves));
        }
        if (effects.provisionalSaveSnapshot) {
            const EffectTimer timer(timings, SaveProvisional);
            dbManager->AsyncSaveMatch(std::move(*effects.provisionalSaveSnapshot), std::nullopt);
        }
        const auto saveMatch = [&](MatchSaveSnapshot snapshot) {
            const EffectTimer timer(timings, SaveMatch);
            const auto& guid = snapshot.matchGuid;
            // A rating span settles its own pending row and session in one transaction
            if (!snapshot.resultPending && snapshot.validResult && !guid.empty() &&
                std::any_of(effects.ratingSpans.begin(), effects.ratingSpans.end(), [&](const auto& span) {
                    return std::any_of(span.begin(), span.end(), [&](const auto& write) {
                        return write.matchGuid == guid && write.account == snapshot.myPrimaryId && write.confirmedWin.has_value();
                    });
                })) return;
            const auto contains = [&](const auto& guids) {
                return std::find(guids.rbegin(), guids.rend(), guid) != guids.rend();
            };
            const bool inSession = live && (guid.empty() ? live->sessionTotals.wins + live->sessionTotals.losses > 0
                                                         : contains(live->sessionMatchGuids) ||
                                                               (live->inactiveSessionMatchGuids && contains(*live->inactiveSessionMatchGuids)) ||
                                                               (live->lastSessionRecap.valid && contains(live->lastSessionRecap.matchGuids)));
            std::optional<SessionBackfillContext> backfill;
            if (!inSession) backfill = CaptureSessionBackfill(live.get());
            dbManager->AsyncSaveMatch(std::move(snapshot), std::move(backfill));
        };
        if (effects.saveMatch) saveMatch(std::move(effects.saveSnapshot));
        for (auto& snapshot : effects.additionalMatchSaves)
            saveMatch(std::move(snapshot));
        if (!effects.ratingSpans.empty()) {
            const EffectTimer timer(timings, UpdateRatings);
            for (auto& span : effects.ratingSpans) {
                std::string owner;
                if (!draining && accountManager) {
                    const auto estimated = std::ranges::find_if(span, [](const MatchRatingWrite& write) {
                        return write.attribution.coverage == database::repository::RatingCoverage::Covered &&
                               write.attribution.post.state == database::repository::RatingSideState::Estimated;
                    });
                    if (estimated != span.end()) owner = estimated->account;
                }
                dbManager->AsyncApplyRatingSpan(std::move(span));
                if (!owner.empty()) {
                    dbManager->AsyncAfterQueuedSaves([weak = std::weak_ptr(accountManager), owner = std::move(owner)] {
                        if (const auto accounts = weak.lock()) accounts->RequestRatingRecovery(owner);
                    });
                }
            }
        }
        if (effects.updateSession) {
            const EffectTimer timer(timings, UpdateSession);
            auto backfill = prepareSession(*effects.updateSession);
            dbManager->AsyncUpdateSession(std::move(*effects.updateSession), std::move(backfill));
        }
    }

    if (!draining && effects.fetchPostMatch && mmrFetcher) {
        const EffectTimer timer(timings, FetchPostMatchRank);
        mmrFetcher->EnqueuePostMatch(std::move(*effects.fetchPostMatch));
    }
    if (!draining && effects.retryPostMatch && mmrFetcher) {
        const EffectTimer timer(timings, RetryPostMatchRank);
        mmrFetcher->RetryPostMatch(std::move(effects.retryPostMatch->request), effects.retryPostMatch->delay);
    }
    if (!draining && effects.retryRoster && mmrFetcher)
        mmrFetcher->RetryRoster(std::move(*effects.retryRoster));
    if (!draining && dbManager && sessionState && sessionState->liveMatch && !effects.fetchEncounterQueue.empty()) {
        const EffectTimer timer(timings, FetchEncounters);
        const auto snapshot = sessionState->liveMatch->GetSnapshot();
        const std::weak_ptr<SessionMailbox> mailbox = sessionState->mailbox;
        for (auto& pid : effects.fetchEncounterQueue) {
            dbManager->AsyncGetPlayerEncounterRecord(snapshot->myPrimaryId, std::move(pid),
                                                     [mailbox, generation = snapshot->activeMatchGeneration](
                                                         const std::string& account, const std::string& playerId, const PersonRecord& record) {
                                                         if (const auto inbox = mailbox.lock())
                                                             inbox->Post(EncounterRecord{account, playerId, record, generation});
                                                     });
        }
    }
}
