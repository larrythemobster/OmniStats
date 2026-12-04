#pragma once

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "core/effects/SideEffects.hpp"
#include "core/state/LiveMatchSnapshot.hpp"
#include "core/state/MatchState.hpp"
#include "network/telemetry/TelemetryEvents.hpp"

struct ReducerContext;
SessionBackfillContext CaptureSessionBackfill(const LiveMatchSnapshot* live);

class LiveMatchStore {
  public:
    LiveMatchStore();
    explicit LiveMatchStore(MatchState initialState);
    ~LiveMatchStore() = default;

    std::shared_ptr<const LiveMatchSnapshot> GetSnapshot() const;

    template <class F>
    auto Update(F&& fn) {
        if constexpr (std::is_void_v<std::invoke_result_t<F, MatchState&>>) {
            std::forward<F>(fn)(m_state);
            PublishSnapshot();
        } else {
            auto result = std::forward<F>(fn)(m_state);
            PublishSnapshot();
            return result;
        }
    }

    SideEffects ApplyEvent(const TelemetryEvents::TelemetryEvent& event, const ReducerContext& context);

    void SetLocalPrimaryId(const std::string& primaryId);

  private:
    friend class SessionCore;
    void PublishSnapshot(bool rosterMetadataChanged = true);

    std::atomic<std::shared_ptr<const LiveMatchSnapshot>> m_snapshot;

    MatchState m_state;
};
