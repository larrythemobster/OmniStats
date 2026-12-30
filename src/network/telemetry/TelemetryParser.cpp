#include "network/telemetry/TelemetryParser.hpp"
#include "core/config/Config.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#include <cctype>
#include <nlohmann/json.hpp>
#include <iostream>
#include <stdexcept>
#include <thread>

TelemetryParser::TelemetryParser() : m_socket(m_ioContext) {}

TelemetryParser::~TelemetryParser() {
    Stop();
}

void TelemetryParser::Stop() {
    m_stopping.store(true);
}

void TelemetryParser::ConnectAndRead(MessageCallback onMessage, std::function<void()> onConnected,
                                     std::function<bool()> shouldReconnect) {
    if (m_stopping.load()) return;
    if (m_socket.is_open()) {
        asio::error_code ec;
        m_socket.close(ec);
    }
    ConfigData conf = Config::Read();
    asio::ip::tcp::endpoint endpoint(asio::ip::make_address(conf.host), static_cast<asio::ip::port_type>(conf.port));

    constexpr int maxBindAttempts = 4;
    bool safeSourcePortBound = false;
    for (int attempt = 0; attempt < maxBindAttempts; ++attempt) {
        m_socket = asio::ip::tcp::socket(m_ioContext);

        asio::error_code ec;
        m_socket.open(endpoint.protocol(), ec);
        if (ec) {
            throw asio::system_error(ec);
        }

        m_socket.bind(asio::ip::tcp::endpoint(endpoint.protocol(), 0), ec);
        if (ec) {
            asio::error_code closeEc;
            m_socket.close(closeEc);
            throw asio::system_error(ec);
        }

        const auto localEndpoint = m_socket.local_endpoint(ec);
        if (ec) {
            asio::error_code closeEc;
            m_socket.close(closeEc);
            throw asio::system_error(ec);
        }

        if (localEndpoint.port() != endpoint.port()) {
            safeSourcePortBound = true;
            break;
        }

        m_socket.close(ec);
    }

    if (!safeSourcePortBound) {
        throw std::runtime_error("Could not allocate a safe Stats API source port");
    }

    std::cout << "[StatsClient] Connecting to " << conf.host << ":" << conf.port << "...\n";

    asio::steady_timer timer(m_ioContext, std::chrono::seconds(5));
    asio::error_code connect_ec;
    bool connect_done = false;

    m_socket.async_connect(endpoint, [&](const asio::error_code& ec) {
        connect_ec = ec;
        connect_done = true;
        timer.cancel();
    });

    timer.async_wait([&](const asio::error_code&) {
        if (!connect_done) {
            asio::error_code cancel_ec;
            m_socket.close(cancel_ec);
        }
    });

    m_ioContext.restart();
    while (!connect_done && !m_stopping.load()) {
        m_ioContext.run_for(std::chrono::milliseconds(20));
    }
    if (m_stopping.load()) {
        asio::error_code ec;
        m_socket.close(ec);
        timer.cancel();
    }
    m_ioContext.restart();
    m_ioContext.run();
    if (m_stopping.load()) return;

    if (connect_ec || !m_socket.is_open()) {
        throw std::runtime_error(connect_ec ? connect_ec.message() : "Connect timeout");
    }

    asio::error_code endpointEc;
    const auto localEndpoint = m_socket.local_endpoint(endpointEc);
    if (endpointEc) {
        throw asio::system_error(endpointEc);
    }

    const auto remoteEndpoint = m_socket.remote_endpoint(endpointEc);
    if (endpointEc) {
        throw asio::system_error(endpointEc);
    }

    if (localEndpoint == remoteEndpoint) {
        asio::error_code closeEc;
        m_socket.close(closeEc);
        throw std::runtime_error("Rejected Stats API TCP self-connection");
    }

    std::cout << "[StatsClient] Connected to Rocket League!\n";
    if (m_telemetry) m_telemetry->RecordMilestone(TelemetryManager::Milestone::StatsApiConnected);
    if (onConnected) onConnected();

    m_socket.non_blocking(true);

    std::string dataBuffer;
    char readBuf[4096];

    while (!m_stopping.load()) {
        asio::error_code ec;
        if (shouldReconnect && shouldReconnect()) {
            m_socket.close(ec);
            return;
        }
        size_t length = m_socket.read_some(asio::buffer(readBuf), ec);

        if (m_stopping.load()) {
            return;
        }

        if (ec) {
            if (ec == asio::error::would_block || ec == asio::error::try_again) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            throw asio::system_error(ec);
        }

        dataBuffer.append(readBuf, length);

        if (dataBuffer.size() > 1024 * 1024) {
            std::cerr << "[StatsClient] Error: Network packet buffer exceeded 1MB. Clearing buffer.\n";
            dataBuffer.clear();
            throw std::runtime_error("Network buffer limit exceeded");
        }

        size_t searchPos = 0;
        while (searchPos < dataBuffer.size()) {
            if (std::isspace(static_cast<unsigned char>(dataBuffer[searchPos]))) {
                searchPos++;
                continue;
            }
            if (dataBuffer[searchPos] != '{') {
                searchPos++;
                continue;
            }

            int braceCount = 0;
            bool inString = false;
            bool isEscaped = false;
            size_t endIdx = std::string::npos;

            for (size_t i = searchPos; i < dataBuffer.size(); ++i) {
                char c = dataBuffer[i];
                if (isEscaped) {
                    isEscaped = false;
                } else if (c == '\\') {
                    isEscaped = true;
                } else if (c == '"') {
                    inString = !inString;
                } else if (!inString) {
                    if (c == '{')
                        braceCount++;
                    else if (c == '}') {
                        braceCount--;
                        if (braceCount == 0) {
                            endIdx = i;
                            break;
                        }
                    }
                }
            }

            if (endIdx != std::string::npos) {
                std::string jsonStr = dataBuffer.substr(searchPos, endIdx - searchPos + 1);
                if (onMessage) onMessage(jsonStr);
                searchPos = endIdx + 1;
            } else {
                break;
            }
        }

        if (searchPos > 0) {
            if (searchPos >= dataBuffer.size())
                dataBuffer.clear();
            else
                dataBuffer.erase(0, searchPos);
        }
    }
}
