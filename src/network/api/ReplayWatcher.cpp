#include "network/api/ReplayWatcher.hpp"

#include <asio.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <utility>

namespace {
    using namespace std::chrono_literals;
    using asio::ip::tcp;
    using nlohmann::json;
    using ReplayWatcher::Result;

    constexpr int kAttempts = 3;
    constexpr size_t kMaxMessage = 4 * 1024 * 1024;

    bool SameGuid(const std::string& a, const std::string& b) {
        return std::ranges::equal(a, b, [](unsigned char x, unsigned char y) { return std::toupper(x) == std::toupper(y); });
    }

    int PlayerShortcut(const json& data, const std::string& primaryId) {
        const auto players = data.find("Players");
        if (players == data.end()) return -1;
        int shortcut = -1;
        bool found = false;
        for (const auto& player : *players) {
            const auto id = player.find("PrimaryId");
            if (id == player.end() || *id != primaryId) continue;
            if (found) return -1;
            found = true;
            shortcut = player.value("Shortcut", -1);
        }
        if (shortcut < 0) return -1;
        const auto sharesShortcut = [&](const json& p) { return p.is_object() && p.value("Shortcut", -1) == shortcut; };
        return std::count_if(players->begin(), players->end(), sharesShortcut) == 1 ? shortcut : -1;
    }

    struct GameState {
        bool seen = false, replay = false;
        std::string guid;
        int frame = -1;
        int target = -1;
        int shortcut = -1;
    };

    // The game sends no replies, so each command is confirmed from the state it broadcasts. Reading must
    // continue throughout: an unread socket stalls the game's updates for every client.
    class GameSocket {
      public:
        explicit GameSocket(const std::string& primaryId) : m_primaryId(primaryId) {}

        GameState state;

        bool Connect(const std::string& host, int port) {
            asio::error_code error;
            const auto address = asio::ip::make_address(host, error);
            if (error) return false;
            bool connected = false;
            m_socket.async_connect({address, static_cast<asio::ip::port_type>(port)}, [&](const asio::error_code& ec) { connected = !ec; });
            m_io.run_for(2s);
            if (!connected) {
                m_socket.close(error);
                m_io.restart();
                m_io.run();
                return false;
            }
            Write("GET / HTTP/1.1\r\nHost: " + host + ":" + std::to_string(port) +
                  "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: b21uaXN0YXRzLXJlcGxheQ==\r\nSec-WebSocket-Version: 13\r\n\r\n");
            const auto deadline = std::chrono::steady_clock::now() + 2s;
            while (!m_closed && std::chrono::steady_clock::now() < deadline) {
                Poll(50ms);
                const auto end = m_buffer.find("\r\n\r\n");
                if (end == std::string::npos) continue;
                if (!m_buffer.starts_with("HTTP/1.1 101")) return false;
                m_buffer.erase(0, end + 4);
                m_open = true;
                ReadFrames();
                return !m_closed;
            }
            return false;
        }

        void Send(const char* command, const json& data) {
            const std::string text = json{{"Command", command}, {"Data", data}}.dump(-1, ' ', false, json::error_handler_t::replace);
            // Clients must mask frames. A zero mask leaves the payload as is.
            std::string frame{static_cast<char>(0x81)};
            if (text.size() < 126) {
                frame += static_cast<char>(0x80 | text.size());
            } else {
                frame += static_cast<char>(0x80 | 126);
                frame += static_cast<char>(text.size() >> 8);
                frame += static_cast<char>(text.size() & 0xFF);
            }
            frame.append(4, '\0');
            Write(frame + text);
        }

        void Poll(std::chrono::milliseconds time) {
            if (m_closed) return;
            if (!m_reading) {
                m_reading = true;
                m_socket.async_read_some(asio::buffer(m_chunk), [this](const asio::error_code& ec, size_t size) {
                    m_reading = false;
                    m_closed = m_closed || ec;
                    m_buffer.append(m_chunk.data(), size);
                    if (m_open) ReadFrames();
                });
            }
            m_io.restart();
            m_io.run_for(time);
        }

        bool Closed() const {
            return m_closed;
        }

      private:
        void Write(const std::string& bytes) {
            asio::error_code error;
            asio::write(m_socket, asio::buffer(bytes), error);
            if (error) m_closed = true;
        }

        void ReadFrames() {
            size_t used = 0;
            while (!m_closed && m_buffer.size() - used >= 2) {
                const auto byte = [&](size_t i) { return static_cast<uint8_t>(m_buffer[used + i]); };
                const size_t extra = (byte(1) & 0x7F) == 126 ? 2 : (byte(1) & 0x7F) == 127 ? 8
                                                                                           : 0;
                if (m_buffer.size() - used < 2 + extra) break;
                uint64_t size = extra ? 0 : byte(1) & 0x7F;
                for (size_t i = 0; i < extra; ++i)
                    size = size << 8 | byte(2 + i);
                const int opcode = byte(0) & 0x0F;
                if ((byte(1) & 0x80) || size + m_message.size() > kMaxMessage || opcode == 8) {
                    m_closed = true;
                    return;
                }
                if (m_buffer.size() - used < 2 + extra + size) break;
                const bool last = byte(0) & 0x80;
                if (opcode <= 2) {
                    m_message.append(m_buffer, used + 2 + extra, static_cast<size_t>(size));
                    if (last) ReadMessage(std::exchange(m_message, {}));
                }
                used += 2 + extra + static_cast<size_t>(size);
            }
            m_buffer.erase(0, used);
        }

        void ReadMessage(const std::string& text) {
            try {
                const auto message = json::parse(text);
                if (message.at("Event") != "UpdateState") return;
                const auto& raw = message.at("Data");
                const auto data = raw.is_string() ? json::parse(raw.get_ref<const std::string&>()) : raw;
                const auto& game = data.at("Game");
                GameState next{.seen = true};
                next.guid = data.value("MatchGuid", "");
                next.frame = game.value("Frame", -1);
                next.replay = game.value("bReplay", false) && next.frame >= 0;
                if (next.replay) {
                    const auto target = game.find("Target");
                    if (game.value("bHasTarget", false) && target != game.end() && target->is_object())
                        next.target = target->value("Shortcut", -1);
                    next.shortcut = PlayerShortcut(data, m_primaryId);
                }
                state = std::move(next);
            } catch (const json::exception&) {
                // An unreadable update is skipped; the next one follows within 40 ms.
            }
        }

        const std::string& m_primaryId;
        asio::io_context m_io;
        tcp::socket m_socket{m_io};
        std::array<char, 65536> m_chunk{};
        std::string m_buffer, m_message;
        bool m_reading = false, m_open = false, m_closed = false;
    };

    json LoadData(const std::filesystem::path& file) {
        const auto utf8 = [](const std::u8string& text) { return std::string(reinterpret_cast<const char*>(text.data()), text.size()); };
        // The game can't decode escaped backslashes, so the path needs forward slashes.
        const std::string path = utf8(file.generic_u8string());
        if (std::ranges::all_of(path, [](unsigned char c) { return c < 0x80; })) return {{"Path", path}};
        return {{"FileName", utf8(file.stem().u8string())}};
    }
}

Result ReplayWatcher::Watch(const Target& target, const std::string& host, int port, std::stop_token stop, const Timing& timing) {
    if (stop.stop_requested()) return Result::Cancelled;
    if (target.matchGuid.empty()) return Result::NotOpened;
    if (target.primaryId.empty()) return Result::CameraFailed;
    GameSocket game(target.primaryId);
    if (!game.Connect(host, port)) return Result::Unreachable;
    const auto& state = game.state;
    const auto wait = [&](auto&& done, std::chrono::milliseconds limit, bool restoring = false) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (!done() && (restoring || !stop.stop_requested()) && !game.Closed() && std::chrono::steady_clock::now() < deadline)
            game.Poll(50ms);
    };
    const auto open = [&] { return state.replay && SameGuid(state.guid, target.matchGuid); };
    const auto live = [&] { return state.seen && !state.replay; };
    const auto active = [&] { return !stop.stop_requested() && !game.Closed() && open(); };
    const auto failure = [&] {
        if (stop.stop_requested()) return Result::Cancelled;
        if (game.Closed()) return Result::Unreachable;
        return live() ? Result::InMatch : Result::NotOpened;
    };

    // Menus send no updates.
    wait([&] { return state.seen; }, 500ms);
    if (live() || stop.stop_requested() || game.Closed()) return failure();
    if (!open()) {
        game.Send("LoadReplay", LoadData(target.file));
        wait([&] { return open() || live(); }, timing.load);
        if (!active()) return failure();
    }

    // Paused while the camera is set, so the lead-in is not lost.
    game.Send("SetMatchPaused", {{"bPaused", true}});
    const int start = std::max(1, target.frame);
    const auto arrived = [&] { return state.frame >= start && state.frame - start < 60; };
    const auto following = [&] { return state.shortcut >= 0 && state.target == state.shortcut; };
    for (int i = 0; i < kAttempts && active() && !arrived(); ++i) {
        game.Send("SeekReplay", {{"Frame", start}});
        wait([&] { return !open() || arrived(); }, timing.step);
    }

    for (int i = 0; i < kAttempts && active() && arrived() && !following(); ++i) {
        if (state.shortcut >= 0)
            game.Send("ChangePOV", {{"Focus", std::to_string(state.shortcut)}, {"Perspective", "PlayerView"}});
        wait([&] { return !open() || !arrived() || following(); }, timing.step);
    }

    // Even on cancellation, undo our pause only in the replay we paused.
    const bool sought = arrived(), focused = following();
    const auto playing = [&, paused = state.frame] { return state.frame > paused; };
    for (int i = 0; i < kAttempts && open() && !game.Closed() && !playing(); ++i) {
        game.Send("SetMatchPaused", {{"bPaused", false}});
        const bool cancelled = stop.stop_requested();
        wait([&] { return !open() || playing(); }, cancelled ? std::min(150ms, timing.step) : timing.step, cancelled);
        if (cancelled) break;
    }
    if (!active()) return failure();
    if (!playing()) return Result::ResumeFailed;
    if (!sought || !arrived()) return Result::SeekFailed;
    if (!focused || !following()) return Result::CameraFailed;
    return Result::Playing;
}
