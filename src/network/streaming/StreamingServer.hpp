#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include <mutex>
#include <chrono>

namespace Streaming {
    inline constexpr uint16_t kDefaultPort = 18765;

    class PreviewAccess {
      public:
        std::string Issue();
        bool Allows(std::string_view token) const;

      private:
        mutable std::mutex m_mutex;
        std::string m_token;
        std::chrono::steady_clock::time_point m_expires{};
    };

    struct ServerOptions {
        bool lan = false;
        uint16_t port = kDefaultPort;
        std::string token;
        std::shared_ptr<PreviewAccess> preview{};
    };

    class Server {
      public:
        using Provider = std::function<std::string(std::string_view widget, std::string_view playlist, bool hideNames)>;
        Server();
        ~Server();
        Server(const Server&) = delete;
        Server& operator=(const Server&) = delete;
        bool Start(ServerOptions options, Provider provider);
        void Stop();
        uint16_t Port() const;

      private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };

    std::string GenerateToken();
    std::vector<std::string> LanAddresses();
}
