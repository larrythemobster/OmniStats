#pragma once

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include "network/telemetry/TelemetryParser.hpp"
#include "network/telemetry/TelemetryRecorder.hpp"

class SessionMailbox;
class SessionState;
class TelemetryManager;

class StatsClient {
  public:
    StatsClient(std::shared_ptr<SessionState> state, std::shared_ptr<SessionMailbox> mailbox);
    ~StatsClient();

    void Start();
    void Stop();
    void SetTelemetryManager(std::shared_ptr<TelemetryManager> tm) {
        m_parser.SetTelemetryManager(std::move(tm));
    }

  private:
    void RunLoop();

    std::shared_ptr<SessionState> m_state;
    std::shared_ptr<SessionMailbox> m_mailbox;
    TelemetryParser m_parser;
    std::jthread m_workerThread;
    std::atomic<bool> m_isRunning{false};
    std::optional<TelemetryRecorder> m_recorder;
};
