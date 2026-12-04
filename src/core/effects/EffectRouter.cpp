#include "core/effects/EffectRouter.hpp"

#include "core/config/Config.hpp"
#include "database/DatabaseManager.hpp"
#include "network/DiscordManager.hpp"
#include "network/mmr/MmrService.hpp"
#include "core/accounts/AccountManager.hpp"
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

void EffectRouter::Route(SideEffects&& effects,
                         const std::shared_ptr<DatabaseManager>& dbManager,
                         const std::shared_ptr<DiscordManager>& discordManager,
                         const std::shared_ptr<MmrService>& mmrFetcher,
                         const std::shared_ptr<AccountManagerService>& accountManager,
                         const std::shared_ptr<SessionState>& sessionState,
                         bool draining,
                         Timings* timings) {
    if (effects.selectMmrOwner && sessionState) {
        const EffectTimer timer(timings, SelectOwner);
        sessionState->history.Mutate([&](auto& data) {
            sessionState->selectMmrOwnerLocked(*effects.selectMmrOwner, data);
        });
    }
    if (effects.closeSessionIfInactiveAtUnix && sessionState && sessionState->liveMatch) {
        const EffectTimer timer(timings, CloseIdleSession);
        sessionState->history.Mutate([&](auto& data) {
            if (sessionState->liveMatch->CloseSessionBeforeNewMatch(*effects.closeSessionIfInactiveAtUnix, data)) {
                effects.persistSession = sessionState->liveMatch->GetSnapshot()->lastSessionRecap;
            }
        });
    }
    if (effects.persistLocalPrimaryId) {
        const EffectTimer timer(timings, PersistIdentity);
        Config::Update([&id = *effects.persistLocalPrimaryId](ConfigData& c) { c.last_primary_id = id; });
        if (dbManager && !draining) dbManager->AccountStatsModel().Invalidate(*effects.persistLocalPrimaryId);
    }
    if (effects.uiUpdate && sessionState) {
        const EffectTimer timer(timings, UpdateUi);
        const auto& ui = *effects.uiUpdate;
        if (ui.matchReset) {
            sessionState->ui.showOverlay = false;
            sessionState->ui.showMatchSummary = false;
        }
        if (ui.lastMatchStartMs) sessionState->ui.lastMatchStartMs.store(*ui.lastMatchStartMs, std::memory_order_relaxed);
        if (ui.firstCountdownOfMatchMs) sessionState->ui.firstCountdownOfMatchMs.store(*ui.firstCountdownOfMatchMs, std::memory_order_relaxed);
        if (ui.lastCountdownMs) sessionState->ui.lastCountdownMs.store(*ui.lastCountdownMs, std::memory_order_relaxed);
        if (ui.lastGoalMs) sessionState->ui.lastGoalMs.store(*ui.lastGoalMs, std::memory_order_relaxed);
        if (ui.lastMatchEndMs) sessionState->ui.lastMatchEndMs.store(*ui.lastMatchEndMs, std::memory_order_relaxed);
        if (ui.lastPodiumMs) sessionState->ui.lastPodiumMs.store(*ui.lastPodiumMs, std::memory_order_relaxed);
        if (ui.inGoalReplay) sessionState->ui.inGoalReplay.store(*ui.inGoalReplay, std::memory_order_relaxed);
        if (ui.showMatchSummary) sessionState->ui.showMatchSummary = *ui.showMatchSummary;
        if (ui.matchSummaryStartMs) sessionState->ui.matchSummaryStartMs.store(*ui.matchSummaryStartMs, std::memory_order_relaxed);
    }

    if (effects.pendingMatchHistory && sessionState) {
        const EffectTimer timer(timings, PendingHistory);
        sessionState->history.AddPendingRecentMatch(std::move(*effects.pendingMatchHistory));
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
    if (dbManager && (effects.persistSession || effects.saveMatch || effects.provisionalSaveSnapshot || effects.updateSession)) {
        const auto live = sessionState && sessionState->liveMatch ? sessionState->liveMatch->GetSnapshot() : nullptr;
        const auto prepareSession = [&](SessionRecap& recap) {
            auto context = CaptureSessionBackfill(live.get());
            if (recap.account.empty() && recap.mmrOwnerPrimaryId.empty()) recap.account = context.preferredAccount;
            return context;
        };
        if (effects.persistSession) {
            const EffectTimer timer(timings, SaveSession);
            auto backfill = prepareSession(*effects.persistSession);
            dbManager->AsyncSaveSession(std::move(*effects.persistSession), std::move(backfill));
        }
        if (effects.saveMatch) {
            const EffectTimer timer(timings, SaveMatch);
            const auto& guid = effects.saveSnapshot.matchGuid;
            const auto contains = [&](const auto& guids) {
                return std::find(guids.rbegin(), guids.rend(), guid) != guids.rend();
            };
            const bool inSession = live && (guid.empty() ? live->sessionTotals.wins + live->sessionTotals.losses > 0
                                                         : contains(live->sessionMatchGuids) ||
                                                               (live->lastSessionRecap.valid && contains(live->lastSessionRecap.matchGuids)));
            std::optional<SessionBackfillContext> backfill;
            if (!inSession) backfill = CaptureSessionBackfill(live.get());
            dbManager->AsyncSaveMatch(std::move(effects.saveSnapshot), std::move(backfill));
        }
        if (effects.provisionalSaveSnapshot) {
            const EffectTimer timer(timings, SaveProvisional);
            dbManager->AsyncSaveMatch(std::move(*effects.provisionalSaveSnapshot), std::nullopt);
        }
        if (effects.updateSession) {
            const EffectTimer timer(timings, UpdateSession);
            auto backfill = prepareSession(*effects.updateSession);
            dbManager->AsyncUpdateSession(std::move(*effects.updateSession), std::move(backfill));
        }
    }
    if (dbManager && !effects.ratingUpdates.empty()) {
        const EffectTimer timer(timings, UpdateRatings);
        for (auto& update : effects.ratingUpdates) {
            dbManager->AsyncUpdateMatchPlayerMmr(std::move(update.matchGuid), std::move(update.primaryId),
                                                 update.mmr, update.estimated);
        }
    }

    if (effects.resolvedDestroyedMatch && mmrFetcher) {
        const EffectTimer timer(timings, ResolveDestroyed);
        mmrFetcher->ResolvePendingDestroyedMatch(
            effects.resolvedDestroyedMatch->matchGuid,
            effects.resolvedDestroyedMatch->won);
    }
    if (!draining && effects.pendingDestroyedMatch && mmrFetcher) {
        const EffectTimer timer(timings, FetchDestroyedRank);
        mmrFetcher->EnqueuePendingDestroyedMatch(
            *effects.pendingDestroyedMatch);
    }

    if (!draining && effects.postMatchMmrRefresh && mmrFetcher) {
        const EffectTimer timer(timings, FetchPostMatchRank);
        const auto& refresh = *effects.postMatchMmrRefresh;
        mmrFetcher->EnqueuePostMatch(refresh.primaryId,
                                     refresh.name,
                                     refresh.matchGuid,
                                     refresh.playlist,
                                     refresh.previousMmr,
                                     refresh.previousMatches,
                                     refresh.previousMmrIsPlaylistSpecific,
                                     refresh.won,
                                     refresh.provisionalImmediately);
    }
    if (!draining && dbManager && sessionState && sessionState->liveMatch && !effects.fetchEncounterQueue.empty()) {
        const EffectTimer timer(timings, FetchEncounters);
        const auto live = sessionState->liveMatch;
        const auto snapshot = live->GetSnapshot();
        for (auto& pid : effects.fetchEncounterQueue) {
            dbManager->AsyncGetPlayerEncounterRecord(snapshot->myPrimaryId, std::move(pid),
                                                     [live](const std::string& account, const std::string& playerId, const PersonRecord& record) {
                                                         live->UpdatePlayerLifetimeData(account, playerId, record.winsWith, record.lossesWith,
                                                                                        record.winsAgainst, record.lossesAgainst);
                                                     });
        }
    }
}
