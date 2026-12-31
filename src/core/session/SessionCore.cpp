#include "core/session/SessionCore.hpp"

#include <algorithm>
#include <iostream>
#include <map>
#include <objbase.h>
#include <stdexcept>
#include <syncstream>
#include <type_traits>
#include "database/DatabaseManager.hpp"

#include "core/accounts/AccountManager.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "core/reducer/TelemetryReducerDetail.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "core/state/SessionState.hpp"
#include "network/mmr/MmrService.hpp"

namespace {
    constexpr auto ReconnectWindow = std::chrono::minutes(1);

    const std::string* EventMatchGuid(const TelemetryEvent& event) {
        return std::visit([](const auto& ev) -> const std::string* {
            if constexpr (requires { ev.matchGuid; })
                return &ev.matchGuid;
            else
                return nullptr;
        },
                          event);
    }

    bool ChangedLocalPlayer(const TelemetryEvent& event, const std::string& owner) {
        const auto* update = std::get_if<TelemetryEvents::UpdateStateEvent>(&event);
        if (!update || update->bSpectator || update->bReplay || owner.empty() ||
            update->cameraTargetPlayerId.empty() || update->cameraTargetPlayerId == owner) return false;
        return std::ranges::none_of(update->players, [&](const auto& player) { return player.primaryId == owner; });
    }
}

SessionCore::SessionCore(SessionState& state, MmrTimings timings) : m_state(state), m_rankTimings(timings) {
    GUID token;
    if (FAILED(CoCreateGuid(&token))) throw std::runtime_error("Could not create a rating generation token");
    constexpr char hex[] = "0123456789abcdef";
    const auto* bytes = reinterpret_cast<const unsigned char*>(&token);
    auto& run = m_state.liveMatch->m_state.ratingRun;
    run.resize(2 * sizeof(token));
    for (size_t i = 0; i < sizeof(token); ++i) {
        run[2 * i] = hex[bytes[i] >> 4];
        run[2 * i + 1] = hex[bytes[i] & 15];
    }
    m_state.liveMatch->Update([](MatchState& match) { match.SyncSessionMmrChange(); });
}

SideEffects SessionCore::Process(SessionMessage&& message, bool draining) {
    const auto revision = Config::Revision();
    if (revision != m_configRevision) {
        m_settings = ReducerSettings(Config::Read());
        m_configRevision = revision;
        auto& active = *m_state.liveMatch;
        if (active.m_state.pendingRankChecks && UpdatePendingRankChecks(active.m_state)) active.PublishSnapshot(false);
    }
    const auto context = MakeReducerContext(m_settings, message.postedAt.steady, message.postedAt.wall);
    auto& live = *m_state.liveMatch;
    if (m_interrupted && std::chrono::milliseconds(context.nowMs - m_interrupted->lastEventMs) >= ReconnectWindow)
        m_interrupted.reset();
    if (const auto* event = std::get_if<TelemetryEvents::TelemetryEvent>(&message.payload)) {
        auto& match = live.m_state;
        const auto* created = std::get_if<TelemetryEvents::MatchCreatedEvent>(event);
        if (created && (match.finalizedMatchGuids.contains(created->matchGuid) ||
                        match.pendingDestroyedMatches.contains(created->matchGuid))) return {};
        if (m_historyFloor != 0 && !match.inMatch) {
            const auto* update = std::get_if<TelemetryEvents::UpdateStateEvent>(event);
            if (update && match.finalizedMatchGuids.contains(update->matchGuid)) return {};
            if (m_waitForNewMatch && !created && (!update || update->matchGuid.empty())) return {};
            m_waitForNewMatch = false;
        }
        bool resumed = false;
        if (!match.inMatch && match.missingGuidAssociationBlockedByReconnect) {
            const auto guid = EventMatchGuid(*event);
            if (std::holds_alternative<TelemetryEvents::ReplayCreatedEvent>(*event)) {
                m_interrupted.reset();
                match.missingGuidAssociationBlockedByReconnect = false;
            } else if (!guid || guid->empty()) {
                return {};
            } else if (m_interrupted && *guid == m_interrupted->matchGuid && !ChangedLocalPlayer(*event, match.myPrimaryId)) {
                match.RestoreInterruptedMatch(std::move(*m_interrupted));
                m_interrupted.reset();
                resumed = true;
            } else if (created || std::holds_alternative<TelemetryEvents::UpdateStateEvent>(*event)) {
                if (match.finalizedMatchGuids.contains(*guid) || match.pendingDestroyedMatches.contains(*guid)) return {};
                if (m_interrupted && *guid != m_interrupted->matchGuid)
                    match.finalizedMatchGuids.insert(std::move(m_interrupted->matchGuid));
                m_interrupted.reset();
            } else if (!std::holds_alternative<TelemetryEvents::MatchEndedEvent>(*event) ||
                       !match.pendingDestroyedMatches.contains(*guid)) {
                return {};
            }
        }
        // A late winner for a pending game doesn't resume the interrupted one.
        m_disconnected = m_interrupted != nullptr;
        m_resetAfterDisconnect = false;
        auto result = TelemetryReducer::ReduceInPlace(match, *event, context);
        const bool enriched = PrepareEffects(match, result.effects);
        if (resumed && !result.effects.pushDiscord) {
            result.effects.pushDiscord = true;
            result.effects.discordSnapshot = TelemetryReducer::BuildDiscordSnapshot(match);
        }
        if (result.snapshotChanged || enriched || resumed) live.PublishSnapshot(result.rosterMetadataChanged || enriched || resumed);
        return std::move(result.effects);
    }
    if (auto* rank = std::get_if<PostMatchResult>(&message.payload)) {
        return ApplyPostMatchResult(std::move(*rank), context, draining);
    }
    if (auto* profile = std::get_if<ProfileResult>(&message.payload)) {
        if (profile->request.reason == MMRRequestReason::TrackedAccount) {
            if (!profile->result.receivedAtMs) profile->result.receivedAtMs = context.nowUnixMs;
            return ApplyTrackedRank(profile->request.primaryId, profile->result, context);
        }
        SideEffects effects;
        ApplyProfileResult(std::move(profile->request), std::move(profile->result), context, effects);
        return effects;
    }
    if (const auto* failed = std::get_if<RosterFetchFailed>(&message.payload)) {
        const auto current = live.GetSnapshot();
        const bool checking = m_pendingRosterChecks.erase(failed->playerId) != 0;
        if (current->activeMatchGeneration == failed->matchGeneration &&
            current->myPrimaryId == failed->account && current->roster.contains(failed->playerId)) {
            live.Update([&](MatchState& match) {
                auto& player = match.roster.at(failed->playerId);
                player.fetched = true;
                player.fetchFailed = true;
                if (checking) UpdatePendingRankChecks(match);
            });
        } else if (checking && UpdatePendingRankChecks(live.m_state)) {
            live.PublishSnapshot(false);
        }
        return {};
    }
    if (const auto* encounter = std::get_if<EncounterRecord>(&message.payload)) {
        const auto current = live.GetSnapshot();
        if (current->myPrimaryId == encounter->account && current->activeMatchGeneration == encounter->matchGeneration &&
            current->roster.contains(encounter->playerId)) {
            live.Update([&](MatchState& match) {
                auto& player = match.roster.at(encounter->playerId);
                player.lifetimeWinsWith = encounter->record.winsWith;
                player.lifetimeLossesWith = encounter->record.lossesWith;
                player.lifetimeWinsAgainst = encounter->record.winsAgainst;
                player.lifetimeLossesAgainst = encounter->record.lossesAgainst;
                player.lifetimeUndecided = encounter->record.undecidedGames;
                player.hasLifetimeData = true;
            });
        }
        return {};
    }
    if (auto* selection = std::get_if<SelectIdentity>(&message.payload)) {
        SideEffects effects;
        live.Update([&](MatchState& match) {
            const bool changed = match.myPrimaryId != selection->primaryId;
            if (changed) m_interrupted.reset();
            match.SelectLocalIdentity(selection->primaryId);
            if (!changed) return;
            TelemetryReducerDetail::CapturePreMatchMmr(match);
            TelemetryReducerDetail::RequeueEncounterRecords(match, effects);
            effects.pushDiscord = true;
            effects.discordSnapshot = TelemetryReducer::BuildDiscordSnapshot(match);
        });
        effects.persistLocalPrimaryId = std::move(selection->primaryId);
        return effects;
    }
    if (std::holds_alternative<ClearLocalIdentity>(message.payload)) {
        live.Update([&](MatchState& match) {
            m_waitForNewMatch = match.inMatch || !match.matchGuid.empty() || m_interrupted;
            if (m_interrupted) {
                match.finalizedMatchGuids.insert(std::move(m_interrupted->matchGuid));
                m_interrupted.reset();
            }
            match.ClearLocalHistory();
            match.pendingRankChecks.reset();
            m_historyFloor = match.sessionGeneration;
        });
        m_reconciler.Clear();
        m_restoredAccounts.clear();
        m_postMatchPolls.clear();
        m_pendingRosterChecks.clear();
        m_localProfile = {};
        m_cachedAccount.clear();
        m_cacheValid = false;
        return {.pushDiscord = true, .persistLocalPrimaryId = std::string{}, .clearKnownPrimaryIds = true};
    }
    if (std::holds_alternative<ResetSession>(message.payload)) {
        m_interrupted.reset();
        SideEffects effects;
        live.Update([&](MatchState& match) {
            if (match.StartNewSession(context.nowUnix, &effects.additionalSessionSaves))
                effects.persistSession = match.lastSessionRecap;
            effects.discordSnapshot = TelemetryReducer::BuildDiscordSnapshot(match);
        });
        effects.pushDiscord = true;
        return effects;
    }

    if (auto* recovered = std::get_if<RecoveredMatchRatings>(&message.payload)) {
        auto& match = live.m_state;
        bool changed = false;
        for (auto& write : recovered->writes) {
            const bool current = match.RatingGeneration(write.account) == write.capture.generation;
            auto* recap = current ? nullptr : match.PreviousSessionFor(write.account);
            if (!current && (!recap || recap->ratingGeneration != write.capture.generation)) continue;
            auto& members = current ? match.ratingMembers : recap->ratingMembers;
            const auto it = std::ranges::lower_bound(members, write.capture.order, {}, &SessionRating::Member::order);
            if (it == members.end() || it->order != write.capture.order || it->account != write.account ||
                it->guid != write.matchGuid || it->key != write.attribution.ratingKey || it->outcomePending)
                continue;
            it->attribution = std::move(write.attribution);
            if (current && match.HasGraphSlot(write.account, it->key, write.matchGuid))
                match.RecordGraphSlot(write.account, it->key, write.matchGuid, 0);
            changed = true;
        }
        if (changed) live.PublishSnapshot(false);
        return {};
    }

    if (const auto* chosen = std::get_if<MatchResultChosen>(&message.payload)) {
        auto& match = live.m_state;
        const auto pending = match.pendingDestroyedMatches.find(chosen->matchGuid);
        if (pending == match.pendingDestroyedMatches.end()) {
            m_reconciler.ResolvePendingDestroyedMatch(chosen->matchGuid, chosen->won);
            if (UpdatePendingRankChecks(match)) live.PublishSnapshot(false);
            return {};
        }
        ResolvedDestroyedMatch resolved{chosen->matchGuid, chosen->won, pending->second.myPrimaryId, pending->second.endedAtUnixMs};
        auto effects = TelemetryReducer::ConfirmPendingDestroyedMatch(match, chosen->matchGuid, chosen->won, context);
        if (effects.saveMatch) effects.resolvedDestroyedMatch = std::move(resolved);
        PrepareEffects(match, effects);
        live.PublishSnapshot();
        return effects;
    }

    const auto& disconnect = std::get<TelemetryDisconnected>(message.payload);
    auto& match = live.m_state;
    const bool reset = !disconnect.rlRunning && m_settings.reset_session_on_close && !m_resetAfterDisconnect;
    if (!m_disconnected) {
        TelemetryReducer::OnTelemetryDisconnected(match);
        const int64_t lastEventMs = match.currentReducerNowMs > 0 ? match.currentReducerNowMs : context.nowMs;
        if (disconnect.rlRunning && match.inMatch && !match.matchFinalized && !match.nonLiveReplayActive &&
            !match.matchGuid.empty() && std::chrono::milliseconds(context.nowMs - lastEventMs) < ReconnectWindow) {
            m_interrupted = std::make_unique<InterruptedMatch>();
            m_interrupted->lastEventMs = lastEventMs;
        }
        match.ClearActiveMatchOnDisconnect(m_interrupted.get());
    }
    if (!disconnect.rlRunning) {
        m_interrupted.reset();
        match.missingGuidAssociationBlockedByReconnect = false;
        match.nonLiveReplayActive = false;
    }
    if (reset) {
        m_resetAfterDisconnect = true;
        std::cout << "[SessionCore] Game closed. Resetting session stats.\n";
    }

    SideEffects effects;
    const auto generation = match.sessionGeneration;
    const bool captured = reset ? match.StartNewSession(context.nowUnix, &effects.additionalSessionSaves)
                                : !m_settings.reset_session_on_close && !m_interrupted &&
                                      match.CloseIdleSession(context.nowUnix, &effects.additionalSessionSaves);
    if (captured) {
        if (reset && m_settings.show_session_recap_on_close) ++match.recapSequence;
        effects.persistSession = match.lastSessionRecap;
    }
    if (!m_disconnected || generation != match.sessionGeneration) {
        live.PublishSnapshot();
        effects.pushDiscord = true;
    }
    m_disconnected = true;
    return effects;
}

namespace {
    using Clock = std::chrono::steady_clock;

    template <class Value>
    size_t MapBytes(const std::map<std::string, Value>& map) {
        size_t bytes = map.size() * sizeof(typename std::map<std::string, Value>::value_type);
        for (const auto& [key, value] : map) {
            bytes += key.capacity();
            if constexpr (std::is_same_v<Value, std::string>) bytes += value.capacity();
        }
        return bytes;
    }

    size_t ProfileBytes(const NormalizedProfileResult& profile) {
        return profile.bestTier.capacity() + profile.bestPlaylistName.capacity() + profile.rankVerificationSource.capacity() +
               profile.displayName.capacity() + MapBytes(profile.playlistMMRs) + MapBytes(profile.playlistMatches) +
               MapBytes(profile.playlistStreaks) + MapBytes(profile.playlistTiers);
    }

    template <class Event>
    size_t PayloadBytes(const Event& event) {
        size_t bytes = 0;
        if constexpr (requires { event.matchGuid; }) bytes += event.matchGuid.capacity();
        if constexpr (requires { event.primaryId; }) bytes += event.primaryId.capacity();
        if constexpr (requires { event.name; }) bytes += event.name.capacity();
        if constexpr (requires { event.playlist; }) bytes += event.playlist.capacity();
        if constexpr (requires { event.localAccount; }) bytes += event.localAccount.capacity();
        if constexpr (std::is_same_v<Event, RosterFetchFailed> || std::is_same_v<Event, EncounterRecord>)
            bytes += event.playerId.capacity() + event.account.capacity();
        if constexpr (requires { event.forfeitScopes; }) {
            bytes += event.forfeitScopes.capacity() * sizeof(TelemetryEvents::ForfeitScope);
        }
        if constexpr (std::is_same_v<Event, TelemetryEvents::UpdateStateEvent>) {
            bytes += event.arena.capacity() + event.arenaAsset.capacity() + event.cameraTargetPlayerId.capacity();
            bytes += event.players.capacity() * sizeof(TelemetryEvents::UpdatePlayerState);
            for (const auto& player : event.players)
                bytes += PayloadBytes(player);
        } else if constexpr (std::is_same_v<Event, TelemetryEvents::BallHitEvent>) {
            bytes += event.hitters.capacity() * sizeof(TelemetryEvents::PlayerRef);
            for (const auto& player : event.hitters)
                bytes += PayloadBytes(player);
        } else if constexpr (std::is_same_v<Event, PostMatchResult>) {
            bytes += PayloadBytes(event.request);
            if (event.profile) bytes += ProfileBytes(*event.profile);
        } else if constexpr (std::is_same_v<Event, ProfileResult>) {
            bytes += PayloadBytes(event.request) + ProfileBytes(event.result);
        } else if constexpr (std::is_same_v<Event, RecoveredMatchRatings>) {
            bytes += event.writes.capacity() * sizeof(MatchRatingWrite);
        }
        return bytes;
    }

    size_t MessageType(const SessionMessage::Payload& payload) {
        if (const auto* event = std::get_if<TelemetryEvents::TelemetryEvent>(&payload)) return event->index();
        return SessionMailbox::TelemetryTypeCount + payload.index() - 1;
    }
}

bool SessionMailbox::Post(SessionMessage::Payload payload, SessionTimestamp postedAt) {
    std::optional<Watermark> watermark;
    {
        std::lock_guard lock(m_mutex);
        if (m_closed) {
            ++m_rejectedPosts;
            return false;
        }
        const size_t bytes = sizeof(Entry) + std::visit([](const auto& event) {
                                 using T = std::decay_t<decltype(event)>;
                                 if constexpr (std::is_same_v<T, TelemetryEvents::TelemetryEvent>) {
                                     return std::visit([](const auto& ev) { return PayloadBytes(ev); }, event);
                                 } else {
                                     return PayloadBytes(event);
                                 }
                             },
                                                        payload);
        m_queue.push_back({{std::move(payload), postedAt}, bytes});
        m_queuedBytes += bytes;
        m_peakDepth = (std::max)(m_peakDepth, m_queue.size());
        m_peakQueuedBytes = (std::max)(m_peakQueuedBytes, m_queuedBytes);
        watermark = CheckWatermarkLocked();
    }
    m_ready.notify_one();
    LogWatermark(watermark);
    return true;
}

std::string SessionMailbox::DeleteLocalHistory(std::shared_ptr<const LocalHistoryReview> reviewed) {
    auto completion = std::make_shared<std::promise<std::string>>();
    auto result = completion->get_future();
    if (!Post(ClearLocalIdentity{std::move(completion), std::move(reviewed)})) return "The session is shutting down.";
    return result.get();
}

void SessionMailbox::Close() {
    {
        std::lock_guard lock(m_mutex);
        m_closed = true;
    }
    m_ready.notify_one();
}

bool SessionMailbox::IsClosed() const {
    std::lock_guard lock(m_mutex);
    return m_closed;
}

std::chrono::steady_clock::duration SessionMailbox::OldestAgeLocked() const {
    return m_queue.empty() ? Clock::duration{} : (std::max)(Clock::duration{}, Clock::now() - m_queue.front().message.postedAt.steady);
}

SessionMailbox::Metrics SessionMailbox::GetMetrics() const {
    Metrics metrics;
    {
        std::lock_guard lock(m_mutex);
        metrics.depth = m_queue.size();
        metrics.peakDepth = m_peakDepth;
        metrics.queuedBytes = m_queuedBytes;
        metrics.peakQueuedBytes = m_peakQueuedBytes;
        metrics.oldestAge = OldestAgeLocked();
        metrics.peakOldestAge = (std::max)(m_peakOldestAge, metrics.oldestAge);
        metrics.rejectedPosts = m_rejectedPosts;
    }
    for (size_t i = 0; i < m_messageTimes.size(); ++i)
        metrics.messages[i] = m_messageTimes[i].Read();
    for (size_t i = 0; i < m_effectTimes.size(); ++i)
        metrics.effects[i] = m_effectTimes[i].Read();
    return metrics;
}

std::optional<SessionMailbox::Watermark> SessionMailbox::CheckWatermarkLocked() {
    const auto age = OldestAgeLocked();
    m_peakOldestAge = (std::max)(m_peakOldestAge, age);
    const auto depth = m_queue.size();
    if (depth < m_nextDepthWarning && age < m_nextAgeWarning) return std::nullopt;
    if (depth >= m_nextDepthWarning) m_nextDepthWarning *= 2;
    if (age >= m_nextAgeWarning) {
        do {
            m_nextAgeWarning *= 2;
        } while (age >= m_nextAgeWarning);
    }
    return Watermark{depth, m_queuedBytes, age};
}

void SessionMailbox::LogWatermark(const std::optional<Watermark>& watermark) {
    if (!watermark) return;
    std::osyncstream(std::cerr) << "[SessionCore] Mailbox depth=" << watermark->depth
                                << " oldest_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(watermark->oldest).count()
                                << " queued_bytes~=" << watermark->bytes << '\n';
}

std::optional<SessionMailbox::Entry> SessionMailbox::Take() {
    std::unique_lock lock(m_mutex);
    m_ready.wait(lock, [this] { return m_closed || !m_queue.empty(); });
    if (m_queue.empty()) return std::nullopt;
    const auto watermark = CheckWatermarkLocked();
    auto entry = std::move(m_queue.front());
    m_queue.pop_front();
    m_queuedBytes -= entry.bytes;
    lock.unlock();
    LogWatermark(watermark);
    return entry;
}

SessionCoreThread::SessionCoreThread(std::shared_ptr<SessionState> state,
                                     std::shared_ptr<DatabaseManager> db,
                                     std::shared_ptr<DiscordManager> discord,
                                     std::shared_ptr<MmrService> mmr,
                                     std::shared_ptr<AccountManagerService> accounts)
    : m_mailbox(state->mailbox), m_state(std::move(state)), m_db(std::move(db)), m_discord(std::move(discord)),
      m_mmr(std::move(mmr)), m_accounts(std::move(accounts)) {
    if (m_mmr) m_mmr->SetMailbox(m_mailbox);
}

SessionCoreThread::~SessionCoreThread() {
    Stop();
}

void SessionCoreThread::Start() {
    if (!m_worker.joinable() && !m_mailbox->IsClosed()) m_worker = std::jthread(&SessionCoreThread::Run, this);
}

void SessionCoreThread::Stop() {
    if (m_db) m_db->SuppressReadModelRefreshes();
    m_mailbox->Close();
    if (!m_worker.joinable() && m_mailbox->GetMetrics().depth != 0) m_worker = std::jthread(&SessionCoreThread::Run, this);
    if (m_worker.joinable()) {
        const auto started = Clock::now();
        m_worker.join();
        if (Clock::now() - started >= std::chrono::seconds(5)) {
            std::cerr << "[SessionCore] Shutdown drain exceeded 5 seconds.\n";
        }
    }
}

void SessionCoreThread::Run() {
    SessionCore core(*m_state, m_mmr ? m_mmr->Timings() : MmrTimings{});
    if (m_db && !m_mailbox->IsClosed()) {
        try {
            auto matches = m_db->LoadOpenRatingWork();
            std::map<std::pair<std::string, std::string>, int64_t> streams;
            for (const auto& saved : matches) {
                const auto& key = saved.match.attribution.ratingKey;
                if (PlaylistMetadata::UniqueRankBucket(key) < 0) continue;
                auto owner = TrackedAccounts::CanonicalRatingOwner(saved.match.account);
                if (owner.empty()) continue;
                auto [it, inserted] = streams.try_emplace(std::pair{std::move(owner), key}, saved.endedAtMs / 1000);
                if (!inserted) it->second = (std::min)(it->second, saved.endedAtMs / 1000);
            }
            core.ResumeRatingWork(std::move(matches));
            const auto context = MakeReducerContext();
            for (const auto& [stream, since] : streams) {
                const auto& [owner, key] = stream;
                const int bucket = PlaylistMetadata::UniqueRankBucket(key);
                for (const auto& sample : m_db->LoadRatingObservations(owner, key, since)) {
                    if (sample.observedAtUnix > context.nowUnix) continue;
                    NormalizedProfileResult profile{
                        .playlistMMRs = {{key, sample.mmr}}, .playlistMatches = {{key, *sample.matchesPlayed}}, .rankVerificationSource = sample.source == "Tracker" ? "Tracker" : "ServerA", .counterBuckets = {{key, bucket}}, .receivedAtMs = sample.observedAtUnix * 1000};
                    auto recovered = core.ApplyTrackedRank(owner, profile, context);
                    if (!recovered.ratingSpans.empty())
                        EffectRouter::Route(std::move(recovered), m_db, nullptr, nullptr, nullptr, m_state, true);
                }
            }
            core.RequestRestoredRatings(m_mmr.get());
            if (m_accounts) {
                m_db->AsyncAfterQueuedSaves([weak = std::weak_ptr(m_accounts)] {
                    if (const auto accounts = weak.lock()) accounts->RequestRatingRecovery();
                });
            }
        } catch (const std::exception& e) {
            std::cerr << "[SessionCore] Could not resume rating work: " << e.what() << "\n";
        }
    }
    while (auto entry = m_mailbox->Take()) {
        const auto started = Clock::now();
        const auto type = MessageType(entry->message.payload);
        std::shared_ptr<std::promise<std::string>> deletion;
        if (auto* clear = std::get_if<ClearLocalIdentity>(&entry->message.payload)) {
            // Drain earlier saves before clearing live state or accepting another result.
            deletion = std::move(clear->completion);
            std::string error;
            if (!m_db || !m_db->DeleteLocalMatchHistory(error, clear->reviewed.get())) {
                if (deletion) deletion->set_value(error.empty() ? "Database is unavailable." : std::move(error));
                continue;
            }
            if (m_mmr) m_mmr->Queue().CancelMatchRequests();
        }
        auto effects = core.Process(std::move(entry->message), m_mailbox->IsClosed());
        EffectRouter::Route(std::move(effects), m_db, m_discord, m_mmr, m_accounts, m_state,
                            m_mailbox->IsClosed(), &m_mailbox->m_effectTimes);
        if (deletion) deletion->set_value({});
        m_mailbox->m_messageTimes[type].Add(Clock::now() - started);
    }
}
