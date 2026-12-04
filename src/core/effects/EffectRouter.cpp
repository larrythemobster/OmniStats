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

void EffectRouter::Route(SideEffects&& effects,
                         std::shared_ptr<DatabaseManager> dbManager,
                         std::shared_ptr<DiscordManager> discordManager,
                         std::shared_ptr<MmrService> mmrFetcher,
                         std::shared_ptr<AccountManagerService> accountManager,
                         std::shared_ptr<SessionState> sessionState) {
    if (effects.selectMmrOwner && sessionState) {
        sessionState->history.Mutate([&](auto& data) {
            sessionState->selectMmrOwnerLocked(*effects.selectMmrOwner, data);
        });
    }
    if (effects.closeSessionIfInactiveAtUnix && sessionState && sessionState->liveMatch) {
        sessionState->history.Mutate([&](auto& data) {
            if (sessionState->liveMatch->CloseSessionBeforeNewMatch(*effects.closeSessionIfInactiveAtUnix, data)) {
                effects.persistSession = sessionState->liveMatch->GetSnapshot()->lastSessionRecap;
            }
        });
    }
    if (effects.persistLocalPrimaryId) {
        Config::Update([&id = *effects.persistLocalPrimaryId](ConfigData& c) { c.last_primary_id = id; });
        if (dbManager) dbManager->AccountStatsModel().Invalidate(*effects.persistLocalPrimaryId);
    }
    if (effects.uiUpdate && sessionState) {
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
        if (ui.rosterMmrCategory) sessionState->ui.rosterMmrCategory.store(*ui.rosterMmrCategory, std::memory_order_relaxed);
        if (ui.graphMmrCategory) {
            const auto match = sessionState->liveMatch ? sessionState->liveMatch->GetSnapshot() : nullptr;
            if (!match || sessionState->ui.graphManualMatchGeneration.load() != match->activeMatchGeneration) {
                const auto previous = sessionState->ui.graphMmrCategory.exchange(*ui.graphMmrCategory);
                if (previous != *ui.graphMmrCategory) sessionState->ui.graphOffset.store(0);
            }
        }
        if (ui.rankProgressMmrCategory) sessionState->ui.rankProgressMmrCategory.store(*ui.rankProgressMmrCategory, std::memory_order_relaxed);
    }

    if (effects.pendingMatchHistory && sessionState) {
        sessionState->history.AddPendingRecentMatch(std::move(*effects.pendingMatchHistory));
    }

    if (effects.confirmedLocalAccount && accountManager) {
        accountManager->ObserveLocalAccount(effects.confirmedLocalAccount->primaryId,
                                            effects.confirmedLocalAccount->name);
    }
    if (effects.pushDiscord && discordManager) {
        discordManager->PushPresenceUpdate(effects.discordSnapshot);
    }
    for (const auto& [pid, name] : effects.fetchMmrQueue) {
        if (mmrFetcher) mmrFetcher->Enqueue(pid, name);
    }
    if (dbManager && (effects.persistSession || effects.saveMatch || effects.provisionalSaveSnapshot || effects.updateSession)) {
        const auto live = sessionState && sessionState->liveMatch ? sessionState->liveMatch->GetSnapshot() : nullptr;
        const auto prepareSession = [&](SessionRecap& recap) {
            auto context = CaptureSessionBackfill(live.get());
            if (recap.account.empty() && recap.mmrOwnerPrimaryId.empty()) recap.account = context.preferredAccount;
            return context;
        };
        if (effects.persistSession) {
            auto backfill = prepareSession(*effects.persistSession);
            dbManager->AsyncSaveSession(std::move(*effects.persistSession), std::move(backfill));
        }
        if (effects.saveMatch) {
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
            dbManager->AsyncSaveMatch(std::move(*effects.provisionalSaveSnapshot), std::nullopt);
        }
        if (effects.updateSession) {
            auto backfill = prepareSession(*effects.updateSession);
            dbManager->AsyncUpdateSession(std::move(*effects.updateSession), std::move(backfill));
        }
    }

    if (effects.resolvedDestroyedMatch && mmrFetcher) {
        mmrFetcher->ResolvePendingDestroyedMatch(
            effects.resolvedDestroyedMatch->matchGuid,
            effects.resolvedDestroyedMatch->won);
    }
    if (effects.pendingDestroyedMatch && mmrFetcher) {
        mmrFetcher->EnqueuePendingDestroyedMatch(
            *effects.pendingDestroyedMatch);
    }

    if (effects.postMatchMmrRefresh && mmrFetcher) {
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
    if (dbManager && sessionState && sessionState->liveMatch && !effects.fetchEncounterQueue.empty()) {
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
