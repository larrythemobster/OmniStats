#include "network/api/StatsClient.hpp"

#include <chrono>
#include <iostream>
#include <utility>
#include <windows.h>

#include "core/config/Config.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "core/session/SessionCore.hpp"
#include "ui/UiStatus.hpp"

namespace {
    // Unlike a wall clock, Windows uptime includes sleep without jumping on clock corrections.
    StatsFeedWatchdog::Tick Uptime() {
        return StatsFeedWatchdog::Tick{static_cast<int64_t>(GetTickCount64())};
    }
}

bool StatsFeedWatchdog::ShouldReconnect(Tick now) {
    using namespace std::chrono_literals;
    // A gap in the read loop means the PC or the process was suspended. A quiet menu is normal.
    if (now - std::exchange(lastPoll, now) >= 5s) return true;
    return lastEvent && now - *lastEvent >= 10s;
}

StatsClient::StatsClient(std::shared_ptr<UiStatus> status, std::shared_ptr<SessionMailbox> mailbox)
    : m_status(std::move(status)), m_mailbox(std::move(mailbox)) {
    if (auto recPath = TelemetryRecorder::PathFromEnvironment()) m_recorder.emplace(std::move(*recPath));
}

StatsClient::~StatsClient() {
    Stop();
}

void StatsClient::Start() {
    if (m_isRunning) return;
    m_parser.Start();
    m_isRunning = true;
    m_workerThread = std::jthread(&StatsClient::RunLoop, this);
    std::cout << "[StatsClient] Background thread started.\n";
}

void StatsClient::Stop() {
    m_isRunning = false;
    m_parser.Stop();
    if (m_workerThread.joinable()) m_workerThread.join();
}

void StatsClient::RunLoop() {
    using Connection = StatsApiConfig::Connection;
    bool errorLogged = false;
    while (m_isRunning) {
        StatsFeedWatchdog feed;
        const auto onMessage = [&](const std::string& line) {
            if (m_recorder) m_recorder->Record(line);
            try {
                auto event = TelemetryEvents::ParseWireLine(line);
                if (!event) return;
                const auto stamp = SessionTimestamp::Now();
                const bool first = !feed.lastEvent;
                feed.lastEvent = Uptime();
                m_status->statsApiLastEventUnix.store(
                    std::chrono::duration_cast<std::chrono::seconds>(stamp.wall.time_since_epoch()).count(),
                    std::memory_order_relaxed);
                if (first) {
                    m_status->statsApiConnection.store(Connection::Receiving, std::memory_order_relaxed);
                    if (!Config::ReadFlag(&ConfigData::onboarding_connection_verified) &&
                        (!Config::ReadFlag(&ConfigData::onboarding_completed) || Config::ReadFlag(&ConfigData::onboarding_checklist_pending))) {
                        Config::Update([](ConfigData& c) { c.onboarding_connection_verified = true; });
                    }
                }
                m_mailbox->Post(std::move(*event), stamp);
            } catch (const std::exception& e) {
                std::cout << "[StatsClient] Error processing line: " << e.what() << "\n";
            }
        };
        const auto onConnected = [&] {
            errorLogged = false;
            feed.lastPoll = Uptime();
            m_status->statsApiConnection.store(Connection::WaitingForData, std::memory_order_relaxed);
        };
        bool reconnectNow = false;
        try {
            m_parser.ConnectAndRead(onMessage, onConnected, [&] { return feed.ShouldReconnect(Uptime()); });
            reconnectNow = true;
        } catch (const std::exception& e) {
            if (m_isRunning && !errorLogged) {
                std::cout << "[StatsClient] Connection error: " << e.what() << " (Suppressing further errors until connected)\n";
                errorLogged = true;
            }
        }
        m_status->statsApiConnection.store(Connection::Disconnected, std::memory_order_relaxed);
        if (!m_isRunning) break;
        m_mailbox->Post(TelemetryDisconnected{.rlRunning = StatsApiConfig::IsRocketLeagueRunning()});
        if (reconnectNow) continue; // Probe a silent or suspended connection immediately.

        for (int i = 0; i < 30 && m_isRunning; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}
