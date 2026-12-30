#pragma once
#include "core/state/DiscordPresenceSnapshot.hpp"

#if OMNISTATS_ENABLE_DISCORD
#include <memory>
#include <thread>

class TelemetryManager;
#endif

class DiscordManager {
  public:
#if OMNISTATS_ENABLE_DISCORD
    explicit DiscordManager(std::shared_ptr<TelemetryManager> telemetry = nullptr);
    virtual ~DiscordManager();

    void Initialize();
    void Shutdown();

    // Call whenever match state changes to push an update to Discord
    virtual void PushPresenceUpdate(const DiscordPresenceSnapshot& snapshot);

  private:
    struct WorkerState;
    std::shared_ptr<WorkerState> m_state;
    std::jthread m_worker;
    bool m_detached = false;
    std::shared_ptr<TelemetryManager> m_telemetry;
#else
    virtual ~DiscordManager() = default;
    virtual void PushPresenceUpdate(const DiscordPresenceSnapshot& snapshot) = 0;
#endif
};
