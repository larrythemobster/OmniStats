#pragma once

#include <gtest/gtest.h>

#include "core/session/SessionCore.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "core/state/SessionState.hpp"
#include "network/mmr/MmrService.hpp"

inline RankCounterScope TrackerScope(const std::string& key) {
    return {"Tracker", PlaylistMetadata::ApiPlaylistId(key)};
}

template <class Refresh>
void SeedTrackerBoundary(Refresh& refresh) {
    refresh.counterScope = TrackerScope(refresh.playlist);
    refresh.previousRankAtMs = 1;
    if constexpr (requires { refresh.endedAtUnixMs; })
        refresh.endedAtUnixMs = 1;
    else if (refresh.destroyedAtUnixMs == 0)
        refresh.destroyedAtUnixMs = 1;
}

class ScriptedRanks {
  public:
    ScriptedRanks(SessionCore& core, SessionState& state) : m_core(core), m_state(state) {}

    void Observe(const SideEffects& effects) {
        if (const auto& request = effects.fetchPostMatch) m_requests.emplace(request->matchGuid, *request);
    }

    SideEffects Prepare(SideEffects effects) {
        effects = m_core.PrepareEffects(std::move(effects));
        Observe(effects);
        return effects;
    }

    void Drain(SessionMailbox& mailbox, MmrService* worker = nullptr) {
        mailbox.Close();
        Pump(mailbox, worker);
    }

    void Pump(SessionMailbox& mailbox, MmrService* worker = nullptr) {
        PumpEffects(mailbox, [&](SideEffects effects) {
            if (worker && effects.retryPostMatch) {
                worker->RetryPostMatch(std::move(effects.retryPostMatch->request), effects.retryPostMatch->delay);
            }
        });
    }

    void PumpEffects(SessionMailbox& mailbox, auto&& consume) {
        for (size_t count = mailbox.GetMetrics().depth; count > 0; --count) {
            auto entry = mailbox.Take();
            consume(m_core.Process(std::move(entry->message)));
        }
    }

    std::vector<std::pair<std::string, bool>> confirmations;

    SideEffects Reply(const std::string& guid, int mmr, int matches, SessionTimestamp stamp = SessionTimestamp::Now(),
                      bool rosterFollowup = true, std::string source = "Tracker") {
        const auto it = m_requests.find(guid);
        if (it == m_requests.end()) {
            ADD_FAILURE() << "No post-match request for " << guid;
            return {};
        }
        auto& request = it->second;
        auto scope = TrackerScope(request.playlist);
        scope.source = std::move(source);
        const auto generation = m_state.liveMatch->GetSnapshot()->sessionGeneration;
        if (request.retriesRemaining == 0 && rosterFollowup) {
            NormalizedProfileResult profile;
            profile.playlistMMRs[request.playlist] = mmr;
            profile.playlistMatches[request.playlist] = matches;
            profile.counterBuckets[request.playlist] = scope.bucket;
            profile.rankVerificationSource = scope.source;
            MMRRequest roster{.primaryId = request.primaryId, .name = request.name, .sessionGeneration = generation};
            return Capture(m_core.Process({ProfileResult{std::move(roster), std::move(profile)}, stamp}));
        }
        request.dispatchSessionGeneration = generation;
        auto reply = request;
        reply.retriesRemaining = 0;
        request.retriesRemaining = 0;
        return Capture(m_core.Process({PostMatchResult{std::move(reply), mmr, matches, {}, std::move(scope)}, stamp}));
    }

  private:
    SideEffects Capture(SideEffects effects) {
        if (effects.saveMatch) {
            const auto capture = [&](const auto& match) { confirmations.emplace_back(match.matchGuid, match.winnerTeam == match.myTeam); };
            capture(effects.saveSnapshot);
            for (const auto& save : effects.additionalMatchSaves)
                capture(save);
        }
        return effects;
    }

    SessionCore& m_core;
    SessionState& m_state;
    std::unordered_map<std::string, MMRRequest> m_requests;
};

inline std::vector<GraphSample> PlaylistMatchPoints(const SessionState& state, const std::string& playlist) {
    const auto snapshot = state.liveMatch->GetSnapshot()->sessionGraph;
    const auto* series = snapshot->FindPlaylist(playlist);
    if (!series) return {};
    return {series->raw.begin() + series->OpeningInRawSamples(), series->raw.end()};
}
