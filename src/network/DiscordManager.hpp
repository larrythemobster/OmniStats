#pragma once
#include <string>
#include <memory>
#include <atomic>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <array>

#include "core/state/DiscordPresenceSnapshot.hpp"

namespace discordpp {
    class Client;
}

class TelemetryManager;

class DiscordManager {
  public:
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
};
