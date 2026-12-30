#include "ui/streaming/StreamingService.hpp"
#include "ui/streaming/StreamingSnapshot.hpp"
#include "ui/streaming/StreamingUrls.hpp"
#include "network/streaming/StreamingServer.hpp"
#include "core/config/Config.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "database/DatabaseManager.hpp"
#include "ui/UiState.hpp"
#include "core/pro/EntitlementService.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace Streaming {
    namespace {
        struct CachedReply {
            std::string playlist;
            bool hideNames = false;
            bool pro = false;
            std::string body;
        };

        struct Published {
            std::shared_ptr<const ConfigData> config;
            SnapshotBuilder builder;
            std::shared_ptr<const std::vector<SessionMatchSummary>> recent;

            // Only the server's single I/O thread touches these. One variant per
            // widget bounds storage and a new publication drops all old replies.
            std::array<CachedReply, kWidgets.size()> replies{};

            std::string Reply(std::string_view widget, std::string_view playlist, bool hide, bool pro) {
                auto& cached = replies.at(std::find(kWidgets.begin(), kWidgets.end(), widget) - kWidgets.begin());
                if (!cached.body.empty() && cached.playlist == playlist && cached.hideNames == hide && cached.pro == pro)
                    return cached.body;
                const auto games = recent ? std::span<const SessionMatchSummary>(*recent) : std::span<const SessionMatchSummary>{};
                auto payload = builder.Build(*config, games, widget, playlist, hide);
                ApplyProPerks(payload, *config, pro);
                cached = {std::string(playlist), hide, pro, payload.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace)};
                return cached.body;
            }
        };
    }

    Service::Service(std::shared_ptr<UiState> state, std::shared_ptr<DatabaseManager> database)
        : m_state(std::move(state)), m_database(std::move(database)),
          m_thread([this](std::stop_token stop) {
              try {
                  Run(stop);
              } catch (...) {
                  m_state->status->streamingServerState.store(-1);
              }
          }) {}

    Service::~Service() {
        Stop();
    }
    void Service::Stop() {
        m_thread.request_stop();
        if (m_thread.joinable()) m_thread.join();
    }

    void Service::Run(std::stop_token stop) {
        using namespace std::chrono_literals;

        SnapshotBuilder builder;
        std::atomic<std::shared_ptr<Published>> published;
        Server server;
        std::shared_ptr<const ConfigData> config;
        uint64_t revision = 0;
        ServerOptions running;
        bool attempted = false;
        std::shared_ptr<const LiveMatchSnapshot> previousLive;
        std::shared_ptr<const ConfigData> previousConfig;
        std::shared_ptr<const std::vector<SessionMatchSummary>> previousRecent;
        std::mutex waitMutex;
        std::condition_variable_any wake;
        while (!stop.stop_requested()) {
            const auto currentRevision = Config::Revision();
            if (!config || revision != currentRevision) {
                revision = currentRevision;
                config = std::make_shared<const ConfigData>(Config::Read());
            }
            if (!config->streaming_enabled) {
                if (attempted) {
                    server.Stop();
                    published.store({});
                    previousLive.reset();
                    previousConfig.reset();
                    previousRecent.reset();
                    if (m_database) m_database->StreamingRecentMatchesModel().Clear();
                    builder = {};
                    attempted = false;
                }
                {
                    std::lock_guard lock(m_state->status->streamingMutex);
                    m_state->status->streamingServerState.store(0);
                    m_state->status->streamingActiveOptions = {};
                }
            } else {
                if (config->streaming_token.empty()) {
                    const auto token = GenerateToken();
                    if (!token.empty()) {
                        Config::Update([&](ConfigData& c) {
                            if (c.streaming_enabled && c.streaming_token.empty()) c.streaming_token = token;
                        });
                        continue;
                    }
                }
                ServerOptions desired{config->streaming_lan, static_cast<uint16_t>(std::clamp(config->streaming_port, 1024, 65535)), config->streaming_token};
                if (!attempted || running.lan != desired.lan || running.port != desired.port || running.token != desired.token) {
                    m_state->status->streamingServerState.store(0);
                    server.Stop();
                    published.store({});
                    previousConfig.reset();
                    desired.preview = std::make_shared<PreviewAccess>();
                    running = desired;
                    attempted = true;
                    const bool ok = server.Start(desired, [&published, entitlements = m_state->entitlements](auto widget, auto playlist, bool hide) {
                        const auto data = published.load();
                        if (!data) return std::string("{}");
                        return data->Reply(widget, playlist, hide, entitlements && entitlements->Snapshot().IsPro());
                    });
                    {
                        std::lock_guard lock(m_state->status->streamingMutex);
                        m_state->status->streamingActiveOptions = desired;
                        m_state->status->streamingServerState.store(ok ? 1 : -1);
                    }
                }
                if (server.Port()) {
                    const auto live = m_state->liveMatch->GetSnapshot();
                    if (live != previousLive || config != previousConfig) builder.Observe(live, *config);
                    std::shared_ptr<const std::vector<SessionMatchSummary>> recent;
                    const auto& account = live && !live->myPrimaryId.empty() ? live->myPrimaryId : config->last_primary_id;
                    if (m_database && !account.empty()) {
                        constexpr int limit = kPreviousGamesDefaultLimit;
                        recent = m_database->StreamingRecentMatchesModel().Use(RecentMatchesKey::View{account, limit}).value;
                    }
                    if (live != previousLive || config != previousConfig || recent != previousRecent) {
                        published.store(std::make_shared<Published>(config, builder, recent));
                        previousLive = live;
                        previousConfig = config;
                        previousRecent = std::move(recent);
                    }
                }
            }
            std::unique_lock lock(waitMutex);
            wake.wait_for(lock, stop, 250ms, [] { return false; });
        }
        server.Stop();
        if (m_database) m_database->StreamingRecentMatchesModel().Clear();
        {
            std::lock_guard lock(m_state->status->streamingMutex);
            m_state->status->streamingServerState.store(0);
            m_state->status->streamingActiveOptions = {};
        }
    }
}
