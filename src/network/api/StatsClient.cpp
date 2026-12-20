#include "network/api/StatsClient.hpp"

#include <chrono>
#include <iostream>

#include "core/config/Config.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "core/session/SessionCore.hpp"
#include "ui/UiStatus.hpp"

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
        bool received = false;
        try {
            m_parser.ConnectAndRead([this, &received](const std::string& line) {
                if (m_recorder) m_recorder->Record(line);
                try {
                    if (auto event = TelemetryEvents::ParseWireLine(line)) {
                        if (!received) {
                            m_status->statsApiConnection.store(Connection::Receiving, std::memory_order_relaxed);
                            received = true;
                            if (!Config::ReadFlag(&ConfigData::onboarding_connection_verified) &&
                                (!Config::ReadFlag(&ConfigData::onboarding_completed) || Config::ReadFlag(&ConfigData::onboarding_checklist_pending))) {
                                Config::Update([](ConfigData& c) { c.onboarding_connection_verified = true; });
                            }
                        }
                        m_mailbox->Post(std::move(*event));
                    }
                } catch (const std::exception& e) {
                    std::cout << "[StatsClient] Error processing line: " << e.what() << "\n";
                } }, [this, &errorLogged] {
                errorLogged = false;
                m_status->statsApiConnection.store(Connection::WaitingForData, std::memory_order_relaxed); });
            m_status->statsApiConnection.store(Connection::Disconnected, std::memory_order_relaxed);
        } catch (const std::exception& e) {
            m_status->statsApiConnection.store(Connection::Disconnected, std::memory_order_relaxed);
            if (!m_isRunning) break;
            if (!errorLogged) {
                std::cout << "[StatsClient] Connection error: " << e.what() << " (Suppressing further errors until connected)\n";
                errorLogged = true;
            }
            m_mailbox->Post(TelemetryDisconnected{.rlRunning = StatsApiConfig::IsRocketLeagueRunning()});
        }

        for (int i = 0; i < 30 && m_isRunning; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}
