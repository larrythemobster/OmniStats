#include "network/api/ReplayWatcher.hpp"

#include <asio.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

namespace {
    using namespace std::chrono_literals;
    using asio::ip::tcp;
    using nlohmann::json;
    using ReplayWatcher::Result;

    // Behaves like Rocket League's Stats API WebSocket: no replies, only state updates.
    class FakeGame {
      public:
        bool opensReplays = true, inMenu = true, inReplay = false;
        int ignoredSeeks = 0;
        std::string guid = "other";

        void Start() {
            m_thread = std::jthread([this](std::stop_token stop) { Run(stop); });
        }
        ~FakeGame() {
            m_thread.request_stop();
        }
        int Port() const {
            return m_acceptor.local_endpoint().port();
        }
        std::vector<json> Finish() {
            m_thread.request_stop();
            m_thread.join();
            return m_commands;
        }

      private:
        void Run(std::stop_token stop) {
            m_acceptor.non_blocking(true);
            tcp::socket peer(m_io);
            asio::error_code error;
            while (m_acceptor.accept(peer, error)) {
                if (stop.stop_requested()) return;
                std::this_thread::sleep_for(2ms);
            }
            peer.non_blocking(false);
            std::string in;
            asio::read_until(peer, asio::dynamic_buffer(in), "\r\n\r\n", error);
            in.clear();
            asio::write(peer, asio::buffer(std::string("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n\r\n")), error);
            peer.non_blocking(true);
            while (!stop.stop_requested()) {
                std::array<char, 4096> chunk;
                const size_t size = peer.read_some(asio::buffer(chunk), error);
                if (error && error != asio::error::would_block) return;
                in.append(chunk.data(), size);
                while (TakeCommand(in)) {
                }
                if (!inMenu) Broadcast(peer);
                std::this_thread::sleep_for(5ms);
            }
        }

        bool TakeCommand(std::string& in) {
            if (in.size() < 6) return false;
            const auto byte = [&](size_t i) { return static_cast<unsigned char>(in[i]); };
            size_t size = byte(1) & 0x7F, header = 2;
            if (size == 126) {
                if (in.size() < 8) return false;
                size = byte(2) << 8 | byte(3);
                header = 4;
            }
            if (in.size() < header + 4 + size) return false;
            EXPECT_TRUE(byte(1) & 0x80) << "client frames must be masked";
            std::string text = in.substr(header + 4, size);
            for (size_t i = 0; i < size; ++i)
                text[i] ^= in[header + i % 4];
            in.erase(0, header + 4 + size);
            Apply(m_commands.emplace_back(json::parse(text)));
            return true;
        }

        void Apply(const json& command) {
            const std::string name = command.at("Command");
            const auto& data = command.at("Data");
            if (name == "LoadReplay" && opensReplays) {
                inMenu = m_paused = false;
                inReplay = true;
                guid = "ABC";
                m_frame = 5;
                m_target = -1;
            } else if (name == "SeekReplay" && ignoredSeeks-- <= 0) {
                m_frame = data.at("Frame");
            } else if (name == "ChangePOV") {
                m_target = std::stoi(data.at("Focus").get<std::string>());
            } else if (name == "SetMatchPaused") {
                m_paused = data.at("bPaused");
            }
        }

        void Broadcast(tcp::socket& peer) {
            if (!m_paused) ++m_frame;
            json game{{"bReplay", inReplay}, {"bHasTarget", m_target >= 0}};
            if (inReplay) game["Frame"] = m_frame;
            if (m_target >= 0) game["Target"] = {{"Shortcut", m_target}};
            // The game wraps Data in a string.
            const std::string text = json{{"Event", "UpdateState"},
                                          {"Data", json{{"MatchGuid", guid}, {"Players", {{{"PrimaryId", "Epic|me|0"}, {"Shortcut", 6}}, {{"PrimaryId", "Epic|mate|0"}, {"Shortcut", 5}}}}, {"Game", game}}.dump()}}
                                         .dump();
            std::string frame{static_cast<char>(0x81), 126, static_cast<char>(text.size() >> 8), static_cast<char>(text.size() & 0xFF)};
            asio::error_code error;
            asio::write(peer, asio::buffer(frame + text), error);
        }

        asio::io_context m_io;
        tcp::acceptor m_acceptor{m_io, {asio::ip::address_v4::loopback(), 0}};
        std::vector<json> m_commands;
        bool m_paused = false;
        int m_frame = 5, m_target = -1;
        std::jthread m_thread;
    };

    const ReplayWatcher::Target kTarget{L"C:\\Replays\\Demos\\game.replay", "abc", "Epic|me|0", 2806};
    constexpr ReplayWatcher::Timing kFast{400ms, 200ms};

    Result Watch(const FakeGame& game, const ReplayWatcher::Target& target = kTarget) {
        return ReplayWatcher::Watch(target, "127.0.0.1", game.Port(), {}, kFast);
    }

    std::vector<std::string> Names(const std::vector<json>& commands) {
        std::vector<std::string> names;
        for (const auto& command : commands)
            names.push_back(command.at("Command"));
        return names;
    }

    TEST(ReplayWatcherTest, OpensSeeksAndFollowsThePlayerFromTheMenu) {
        FakeGame game;
        game.Start();
        EXPECT_EQ(Watch(game), Result::Playing);
        const auto commands = game.Finish();
        ASSERT_EQ(Names(commands), (std::vector<std::string>{"LoadReplay", "SetMatchPaused", "SeekReplay", "ChangePOV", "SetMatchPaused"}));
        EXPECT_EQ(commands[0]["Data"], (json{{"Path", "C:/Replays/Demos/game.replay"}}));
        EXPECT_EQ(commands[2]["Data"]["Frame"], 2806);
        EXPECT_EQ(commands[3]["Data"]["Focus"], "6");
        EXPECT_EQ(commands[4]["Data"]["bPaused"], false);
    }

    TEST(ReplayWatcherTest, ReusesTheOpenReplayAndRepeatsAnIgnoredSeek) {
        FakeGame game;
        game.inMenu = false;
        game.inReplay = true;
        game.guid = "ABC";
        game.ignoredSeeks = 1;
        game.Start();
        EXPECT_EQ(Watch(game), Result::Playing);
        EXPECT_EQ(Names(game.Finish()), (std::vector<std::string>{"SetMatchPaused", "SeekReplay", "SeekReplay", "ChangePOV", "SetMatchPaused"}));
    }

    TEST(ReplayWatcherTest, NeverInterruptsALiveMatch) {
        FakeGame game;
        game.inMenu = false;
        game.Start();
        EXPECT_EQ(Watch(game), Result::InMatch);
        EXPECT_TRUE(game.Finish().empty());
    }

    TEST(ReplayWatcherTest, ReportsWhenTheGameIgnoresTheReplayOrIsClosed) {
        FakeGame game;
        game.opensReplays = false;
        game.Start();
        EXPECT_EQ(Watch(game), Result::NotOpened);
        EXPECT_EQ(Names(game.Finish()), std::vector<std::string>{"LoadReplay"});

        asio::io_context io;
        const int closedPort = tcp::acceptor(io, {asio::ip::address_v4::loopback(), 0}).local_endpoint().port();
        EXPECT_EQ(ReplayWatcher::Watch(kTarget, "127.0.0.1", closedPort, {}, kFast), Result::Unreachable);
    }

    TEST(ReplayWatcherTest, UsesTheFileNameWhenThePathIsNotAscii) {
        FakeGame game;
        game.Start();
        auto target = kTarget;
        target.file = L"C:\\Users\\J\u00f6rg\\Demos\\game.replay";
        EXPECT_EQ(Watch(game, target), Result::Playing);
        EXPECT_EQ(game.Finish()[0]["Data"], (json{{"FileName", "game"}}));
    }

    // Set OMNISTATS_WATCH_REPLAY, _GUID, _PLAYER and _FRAME to try a replay in a running game.
    TEST(ReplayWatcherTest, PlaysInTheRunningGame) {
        const auto env = [](const char* name) {
            char value[512]{};
            size_t size = 0;
            getenv_s(&size, value, name);
            return std::string(value);
        };
        const std::string file = env("OMNISTATS_WATCH_REPLAY");
        if (file.empty()) GTEST_SKIP() << "No replay set.";
        const ReplayWatcher::Target target{file, env("OMNISTATS_WATCH_GUID"), env("OMNISTATS_WATCH_PLAYER"), std::stoi(env("OMNISTATS_WATCH_FRAME"))};
        EXPECT_EQ(ReplayWatcher::Watch(target, "127.0.0.1", 49124, {}), Result::Playing);
    }
}
