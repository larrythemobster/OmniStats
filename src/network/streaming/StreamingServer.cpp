#include <asio.hpp>
#include "network/streaming/StreamingServer.hpp"
#include <windows.h>
#include <bcrypt.h>
#include <iphlpapi.h>
#include <algorithm>
#include <tuple>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cctype>
#include <sstream>
#include <thread>
#include <unordered_map>

namespace Streaming {
    namespace {
        using asio::ip::tcp;
        using namespace std::chrono_literals;

        bool IsLanAddress(const asio::ip::address& address) {
            if (!address.is_v4()) return false;
            const auto b = address.to_v4().to_bytes();
            return b[0] == 127 || b[0] == 10 || (b[0] == 172 && b[1] >= 16 && b[1] <= 31) ||
                   (b[0] == 192 && b[1] == 168) || (b[0] == 169 && b[1] == 254);
        }

        std::string Lower(std::string value) {
            for (auto& c : value)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return value;
        }

        std::string_view Trim(std::string_view s) {
            while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
                s.remove_prefix(1);
            while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
                s.remove_suffix(1);
            return s;
        }

        bool ValidToken(std::string_view token) {
            if (token.size() != 64) return false;
            for (char c : token)
                if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f')) return false;
            return true;
        }

        bool TokenMatches(std::string_view a, std::string_view b) {
            if (a.size() != b.size()) return false;
            unsigned difference = 0;
            for (size_t i = 0; i < a.size(); ++i)
                difference |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
            return difference == 0;
        }

        std::string Response(const char* status, std::string_view contentType, std::string_view body) {
            std::string result = std::string("HTTP/1.1 ") + status + "\r\nContent-Type: " + std::string(contentType) +
                                 "\r\nContent-Length: " + std::to_string(body.size()) +
                                 "\r\nConnection: close\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
                                 "Referrer-Policy: no-referrer\r\nContent-Security-Policy: default-src 'none'; script-src 'self'; style-src 'self' 'unsafe-inline'; img-src 'self'; font-src 'self'; connect-src 'self'\r\n\r\n";
            result.append(body);
            return result;
        }

        std::string Error(const char* status) {
            return Response(status, "text/plain; charset=utf-8", status);
        }

        std::string_view Resource(std::string_view name) {
            const std::string key(name);
            const HMODULE module = GetModuleHandleW(nullptr);
            const HRSRC resource = FindResourceA(module, key.c_str(), MAKEINTRESOURCEA(10));
            if (!resource) return {};
            const HGLOBAL loaded = LoadResource(module, resource);
            const auto* bytes = loaded ? static_cast<const char*>(LockResource(loaded)) : nullptr;
            return bytes ? std::string_view(bytes, SizeofResource(module, resource)) : std::string_view{};
        }

        std::string Asset(std::string_view path) {
            struct Entry {
                std::string_view path, resource, type;
            };
            static constexpr Entry entries[] = {
                {"/streaming/index.html", "STREAMING_HTML", "text/html; charset=utf-8"},
                {"/streaming/overlay.js", "STREAMING_JS", "text/javascript; charset=utf-8"},
                {"/streaming/overlay.css", "STREAMING_CSS", "text/css; charset=utf-8"},
                {"/fonts/Inter-Regular.ttf", "FONT_UI_REGULAR", "font/ttf"},
                {"/fonts/Inter-SemiBold.ttf", "FONT_UI_SEMIBOLD", "font/ttf"},
                {"/fonts/JetBrainsMono-Regular.ttf", "FONT_MONO_REGULAR", "font/ttf"},
                {"/fonts/RussoOne-Regular.ttf", "FONT_DISPLAY_REGULAR", "font/ttf"},
            };
            for (const auto& entry : entries) {
                if (path != entry.path) continue;
                const auto body = Resource(entry.resource);
                return body.empty() ? Error("404 Not Found") : Response("200 OK", entry.type, body);
            }
            for (const auto& [prefix, resource, limit] : {std::tuple{"/images/Tiers/", "RANK_TIER_", 23}, std::tuple{"/images/Divisions/", "RANK_DIVISION_", 7}}) {
                if (!path.starts_with(prefix) || !path.ends_with(".png")) continue;
                auto number = path.substr(std::char_traits<char>::length(prefix));
                number.remove_suffix(4);
                int index = -1;
                const auto [end, ec] = std::from_chars(number.data(), number.data() + number.size(), index);
                if (ec != std::errc{} || end != number.data() + number.size() || index < 0 || index > limit) break;
                const auto body = Resource(std::string(resource) + std::to_string(index));
                return body.empty() ? Error("404 Not Found") : Response("200 OK", "image/png", body);
            }
            return Error("404 Not Found");
        }

        std::unordered_map<std::string_view, std::string_view> Query(std::string_view query) {
            std::unordered_map<std::string_view, std::string_view> result;
            while (!query.empty()) {
                const auto amp = query.find('&');
                const auto field = query.substr(0, amp);
                if (const auto eq = field.find('='); eq != std::string_view::npos)
                    result.try_emplace(field.substr(0, eq), field.substr(eq + 1));
                if (amp == std::string_view::npos) break;
                query.remove_prefix(amp + 1);
            }
            return result;
        }

        std::string Handle(std::string request, const tcp::endpoint& peer, const tcp::endpoint& local,
                           const ServerOptions& options, const Server::Provider& provider) {
            if ((!options.lan && !peer.address().is_loopback()) || !IsLanAddress(peer.address())) return Error("403 Forbidden");
            std::istringstream input(request);
            std::string line;
            if (!std::getline(input, line)) return Error("400 Bad Request");
            std::istringstream first(line);
            std::string method, target, version, extra;
            if (!(first >> method >> target >> version) || first >> extra || (version != "HTTP/1.1" && version != "HTTP/1.0"))
                return Error("400 Bad Request");
            if (method != "GET") return Error("405 Method Not Allowed");
            if (target.empty() || target.size() > 4096 || target[0] != '/') return Error("400 Bad Request");
            std::string host;
            bool seenHost = false;
            while (std::getline(input, line) && line != "\r" && !line.empty()) {
                const auto colon = line.find(':');
                if (colon == std::string::npos) return Error("400 Bad Request");
                if (Lower(line.substr(0, colon)) == "host") {
                    if (seenHost) return Error("400 Bad Request");
                    seenHost = true;
                    host = Lower(std::string(Trim(std::string_view(line).substr(colon + 1))));
                }
            }
            const auto suffix = ":" + std::to_string(local.port());
            if (host != local.address().to_string() + suffix &&
                !(local.address().is_loopback() && host == "localhost" + suffix))
                return Error("403 Forbidden");

            const auto qm = target.find('?');
            const auto path = std::string_view(target).substr(0, qm);
            if (path != "/api/streaming") return Asset(path);
            const auto query = Query(qm == std::string::npos ? std::string_view{} : std::string_view(target).substr(qm + 1));
            const auto param = [&](std::string_view name) {
                const auto it = query.find(name);
                return it == query.end() ? std::string_view{} : it->second;
            };
            if (!TokenMatches(param("token"), options.token) &&
                !(peer.address().is_loopback() && options.preview && options.preview->Allows(param("token"))))
                return Error("403 Forbidden");
            auto widget = param("widget");
            if (widget.empty()) widget = "session";
            static constexpr std::array<std::string_view, 8> widgets{"rank", "mmr", "session", "history", "graph", "match", "lobby", "streak"};
            if (std::find(widgets.begin(), widgets.end(), widget) == widgets.end()) return Error("400 Bad Request");
            try {
                return Response("200 OK", "application/json; charset=utf-8",
                                provider(widget, param("playlist"), param("hideNames") == "1"));
            } catch (...) {
                return Error("503 Service Unavailable");
            }
        }

        struct ConnectionLimits {
            size_t total = 0;
            std::unordered_map<std::string, size_t> peers;
        };

        struct Connection : std::enable_shared_from_this<Connection> {
            tcp::socket socket;
            asio::steady_timer timer;
            asio::streambuf buffer{8192};
            std::string response;
            const ServerOptions& options;
            const Server::Provider& provider;
            std::shared_ptr<ConnectionLimits> limits;
            std::string peerKey;
            Connection(tcp::socket s, const ServerOptions& o, const Server::Provider& p, std::shared_ptr<ConnectionLimits> c, std::string peer)
                : socket(std::move(s)), timer(socket.get_executor()), options(o), provider(p),
                  limits(std::move(c)), peerKey(std::move(peer)) {
                ++limits->total;
                ++limits->peers[peerKey];
            }
            ~Connection() {
                --limits->total;
                const auto it = limits->peers.find(peerKey);
                if (it != limits->peers.end() && --it->second == 0) limits->peers.erase(it);
            }
            void Close() {
                asio::error_code ec;
                timer.cancel(ec);
                socket.close(ec);
            }
            void Run() {
                auto self = shared_from_this();
                timer.expires_after(3s);
                timer.async_wait([self](const asio::error_code& ec) { if (!ec) self->Close(); });
                asio::async_read_until(socket, buffer, "\r\n\r\n", [self](const asio::error_code& ec, size_t size) {
                    if (ec) {
                        self->Close();
                        return;
                    }
                    asio::error_code endpointError;
                    const auto peer = self->socket.remote_endpoint(endpointError);
                    if (endpointError) {
                        self->Close();
                        return;
                    }
                    const auto local = self->socket.local_endpoint(endpointError);
                    if (endpointError) {
                        self->Close();
                        return;
                    }
                    std::string request(size, '\0');
                    std::istream stream(&self->buffer);
                    stream.read(request.data(), static_cast<std::streamsize>(size));
                    self->response = Handle(std::move(request), peer, local, self->options, self->provider);
                    asio::async_write(self->socket, asio::buffer(self->response), [self](const asio::error_code&, size_t) { self->Close(); });
                });
            }
        };
    }

    struct Server::Impl {
        ServerOptions options;
        Provider provider;
        asio::io_context io;
        tcp::acceptor acceptor{io};
        std::shared_ptr<ConnectionLimits> connections = std::make_shared<ConnectionLimits>();
        uint16_t port = 0;
        std::jthread thread;
        void Accept() {
            acceptor.async_accept([this](const asio::error_code& ec, tcp::socket socket) {
                if (!ec && connections->total < 64) {
                    asio::error_code endpointError;
                    const auto peer = socket.remote_endpoint(endpointError);
                    if (!endpointError && IsLanAddress(peer.address()) && (options.lan || peer.address().is_loopback())) {
                        const auto key = peer.address().to_string();
                        const auto found = connections->peers.find(key);
                        if (found == connections->peers.end() || found->second < 32)
                            std::make_shared<Connection>(std::move(socket), options, provider, connections, key)->Run();
                    }
                }
                if (acceptor.is_open()) Accept();
            });
        }
    };

    std::string PreviewAccess::Issue() {
        const auto token = GenerateToken();
        if (token.empty()) return {};
        std::lock_guard lock(m_mutex);
        m_token = token;
        m_expires = std::chrono::steady_clock::now() + std::chrono::minutes(10);
        return token;
    }

    bool PreviewAccess::Allows(std::string_view token) const {
        std::lock_guard lock(m_mutex);
        return !m_token.empty() && std::chrono::steady_clock::now() < m_expires && TokenMatches(token, m_token);
    }

    Server::Server() = default;
    Server::~Server() {
        Stop();
    }

    bool Server::Start(ServerOptions options, Provider provider) {
        Stop();
        if (!ValidToken(options.token) || !provider) return false;
        auto impl = std::make_unique<Impl>();
        impl->options = std::move(options);
        impl->provider = std::move(provider);
        const tcp::endpoint endpoint(impl->options.lan ? asio::ip::address_v4::any() : asio::ip::address_v4::loopback(), impl->options.port);
        asio::error_code ec;
        impl->acceptor.open(tcp::v4(), ec);
        if (ec) return false;
        impl->acceptor.bind(endpoint, ec);
        if (ec) return false;
        impl->acceptor.listen(asio::socket_base::max_listen_connections, ec);
        if (ec) return false;
        impl->port = impl->acceptor.local_endpoint(ec).port();
        if (ec) return false;
        impl->Accept();
        impl->thread = std::jthread([p = impl.get()] { p->io.run(); });
        m_impl = std::move(impl);
        return true;
    }

    void Server::Stop() {
        if (!m_impl) return;
        m_impl->io.stop();
        if (m_impl->thread.joinable()) m_impl->thread.join();
        m_impl.reset();
    }

    uint16_t Server::Port() const {
        return m_impl ? m_impl->port : 0;
    }

    std::vector<std::string> LanAddresses() {
        ULONG size = 15000;
        std::vector<unsigned char> storage(size);
        constexpr ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
        auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data());
        ULONG result = GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &size);
        if (result == ERROR_BUFFER_OVERFLOW) {
            storage.resize(size);
            adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data());
            result = GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &size);
        }
        std::vector<std::string> addresses;
        if (result != NO_ERROR) return addresses;
        for (auto* adapter = adapters; adapter; adapter = adapter->Next) {
            if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK ||
                adapter->IfType == IF_TYPE_TUNNEL) continue;
            for (auto* item = adapter->FirstUnicastAddress; item; item = item->Next) {
                const auto* sa = item->Address.lpSockaddr;
                if (!sa || sa->sa_family != AF_INET) continue;
                const auto* v4 = reinterpret_cast<const sockaddr_in*>(sa);
                const asio::ip::address_v4 addr(ntohl(v4->sin_addr.s_addr));
                if (!addr.is_loopback() && IsLanAddress(addr)) addresses.push_back(addr.to_string());
            }
        }
        std::sort(addresses.begin(), addresses.end());
        addresses.erase(std::unique(addresses.begin(), addresses.end()), addresses.end());
        return addresses;
    }

    std::string GenerateToken() {
        std::array<unsigned char, 32> bytes{};
        if (BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return {};
        static constexpr char hex[] = "0123456789abcdef";
        std::string token;
        token.reserve(bytes.size() * 2);
        for (const auto b : bytes) {
            token += hex[b >> 4];
            token += hex[b & 15];
        }
        return token;
    }
}
