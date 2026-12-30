#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include "network/telemetry/TelemetryParser.hpp"
#include "network/telemetry/TelemetryRecorder.hpp"

class SessionMailbox;
struct UiStatus;
class TelemetryManager;

struct StatsFeedWatchdog {
    using Tick = std::chrono::milliseconds;
    Tick lastPoll{};
    std::optional<Tick> lastEvent;

    bool ShouldReconnect(Tick now);
};

class StatsClient {
  public:
    StatsClient(std::shared_ptr<UiStatus> status, std::shared_ptr<SessionMailbox> mailbox);
    ~StatsClient();

    void Start();
    void Stop();
    void SetTelemetryManager(std::shared_ptr<TelemetryManager> tm) {
        m_parser.SetTelemetryManager(std::move(tm));
    }

  private:
    void RunLoop();

    std::shared_ptr<UiStatus> m_status;
    std::shared_ptr<SessionMailbox> m_mailbox;
    TelemetryParser m_parser;
    std::jthread m_workerThread;
    std::atomic<bool> m_isRunning{false};
    std::optional<TelemetryRecorder> m_recorder;
};
