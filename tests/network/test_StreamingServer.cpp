#include <asio.hpp>
#include "../LiveMatchStoreTestAccess.hpp"
#include "../SessionTestState.hpp"
#include <gtest/gtest.h>
#include "network/streaming/StreamingServer.hpp"
#include "core/pro/EntitlementService.hpp"

namespace {
    std::string Request(uint16_t port, const std::string& path, std::string host = {}) {
        asio::io_context io;
        asio::ip::tcp::socket socket(io);
        socket.connect({asio::ip::address_v4::loopback(), port});
        if (host.empty()) host = "127.0.0.1:" + std::to_string(port);
        const auto message = "GET " + path + " HTTP/1.1\r\nHost: " + host + "\r\nConnection: close\r\n\r\n";
        asio::write(socket, asio::buffer(message));
        std::string reply;
        asio::error_code ec;
        asio::read(socket, asio::dynamic_buffer(reply), ec);
        return reply;
    }
}

TEST(StreamingServerTest, RejectsInvalidTokenAndForeignHost) {
    Streaming::Server server;
    const auto token = Streaming::GenerateToken();
    ASSERT_EQ(token.size(), 64);
    ASSERT_TRUE(server.Start({false, 0, token}, [](auto widget, auto, bool hide) {
        return std::string(widget) + (hide ? ":hidden" : ":visible");
    }));
    const auto port = server.Port();
    ASSERT_NE(port, 0);
    EXPECT_NE(Request(port, "/api/streaming").find("403 Forbidden"), std::string::npos);
    EXPECT_NE(Request(port, "/api/streaming?token=" + token, "example.com").find("403 Forbidden"), std::string::npos);
    EXPECT_NE(Request(port, "/api/streaming?token=" + token + "&widget=lobby&hideNames=1").find("lobby:hidden"), std::string::npos);
    EXPECT_NE(Request(port, "/api/streaming?token=" + token + "&widget=invalid").find("400 Bad Request"), std::string::npos);
    EXPECT_NE(Request(port, "/streaming/index.html").find("OmniStats Streaming"), std::string::npos);
    EXPECT_NE(Request(port, "/streaming/overlay.js").find("200 OK"), std::string::npos);
    EXPECT_NE(Request(port, "/streaming/overlay.css").find("200 OK"), std::string::npos);
    EXPECT_NE(Request(port, "/fonts/Inter-Regular.ttf").find("font/ttf"), std::string::npos);
    EXPECT_NE(Request(port, "/images/Divisions/7.png").find("image/png"), std::string::npos);
    EXPECT_NE(Request(port, "/api/streaming", "\r\nHost: 127.0.0.1:" + std::to_string(port)).find("400 Bad Request"), std::string::npos);
    EXPECT_NE(Request(port, "/images/Tiers/20.png").find("image/png"), std::string::npos);
    EXPECT_NE(Request(port, "/../config.json").find("404 Not Found"), std::string::npos);
    server.Stop();
    EXPECT_EQ(server.Port(), 0);
}

#include "core/config/Config.hpp"
#include "database/DatabaseManager.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "ui/UiState.hpp"
#include "ui/streaming/StreamingService.hpp"
#include "ui/streaming/StreamingUrls.hpp"
#include "../TestWait.hpp"
#include <nlohmann/json.hpp>

TEST(StreamingServerTest, RuntimeServiceUsesLiveSnapshotsAndStops) {
    struct Restore {
        ConfigData original = Config::Read();
        ~Restore() {
            Config::Update([&](auto& c) { c = original; }, false);
        }
    } restore;
    asio::io_context io;
    asio::ip::tcp::acceptor reserved(io, {asio::ip::address_v4::loopback(), 0});
    const auto port = reserved.local_endpoint().port();
    reserved.close();
    const auto token = Streaming::GenerateToken();
    Config::Update([&](auto& c) {
        c.streaming_enabled = true;
        c.streaming_lan = false;
        c.streaming_port = port;
        c.streaming_token = token;
        c.streaming_hide_names = false;
        c.streaming_widget = "lobby";
        c.streaming_playlist = "2v2";
        c.streaming_vertical = true;
        c.streaming_anonymous_source = true;
        c.streaming_style = "neon";
    },
                   false);
    auto state = std::make_shared<UiState>();
    state->entitlements = std::make_shared<EntitlementService>(nullptr, nullptr);
    state->entitlements->SetSnapshotForTesting(EntitlementSnapshot{.state = EntitlementSnapshot::State::Inactive});
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](auto& live) {
        live.myPrimaryId = "fixture|private";
        live.inMatch = true;
        live.playlistId = 11;
        live.sessionTotals.wins = 5;
        live.sessionTotals.losses = 3;
        live.roster.emplace(live.myPrimaryId, PlayerData{.primaryId = live.myPrimaryId, .name = "Fixture Self", .team = 0, .playlists = {{"2v2", 1450}}, .playlistTiers = {{"2v2", "Champion III Div III"}}});
    });
    auto database = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(database->Initialize(":memory:"));
    MatchSaveSnapshot match;
    match.arenaName = "DFH Stadium";
    match.matchGuid = "streaming-service-history";
    match.myPrimaryId = "fixture|private";
    match.playlistId = 11;
    match.myTeam = match.winnerTeam = 0;
    match.validResult = true;
    match.score[0] = 4;
    match.score[1] = 2;
    match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .name = "Fixture Self", .team = 0};
    database->SaveMatch(match);
    Streaming::Service service(state, database);
    ASSERT_TRUE(WaitForTestCondition([&] { return state->status->streamingServerState.load() == 1; }));
    const auto historyPath = "/api/streaming?token=" + token + "&widget=history";
    ASSERT_TRUE(WaitForTestCondition([&] { return Request(port, historyPath).find("4-2") != std::string::npos; }));
    {
        const auto free = Request(port, historyPath);
        EXPECT_NE(free.find("\"brand\":true"), std::string::npos);
        EXPECT_NE(free.find("\"style\":\"default\""), std::string::npos);
    }
    state->entitlements->SetSnapshotForTesting(EntitlementSnapshot{.state = EntitlementSnapshot::State::Active});
    {
        const auto pro = Request(port, historyPath);
        EXPECT_NE(pro.find("\"brand\":false"), std::string::npos);
        EXPECT_NE(pro.find("\"style\":\"neon\""), std::string::npos);
    }
    state->entitlements->SetSnapshotForTesting(EntitlementSnapshot{.state = EntitlementSnapshot::State::Inactive});
    match.matchGuid = "streaming-service-next";
    match.score[0] = 5;
    database->SaveMatch(match);
    ASSERT_TRUE(WaitForTestCondition([&] { return Request(port, historyPath).find("5-2") != std::string::npos; }));
    database->RecentMatchesModel().Use(RecentMatchesKey::View{"other-account", 10});
    EXPECT_NE(Request(port, historyPath).find("4-2"), std::string::npos);
    const auto path = "/api/streaming?token=" + token + "&widget=lobby&playlist=2v2";
    ASSERT_TRUE(WaitForTestCondition([&] { return Request(port, path).find("Fixture Self") != std::string::npos; }));
    const auto hidden = Request(port, path + "&hideNames=1");
    EXPECT_NE(hidden.find("\"name\":\"You\""), std::string::npos);
    EXPECT_EQ(hidden.find("Fixture Self"), std::string::npos);
    EXPECT_EQ(hidden.find("\"platform\""), std::string::npos);
    EXPECT_NE(Request(port, path).find("Fixture Self"), std::string::npos);
    const auto duel = Request(port, "/api/streaming?token=" + token + "&widget=lobby&playlist=1v1");
    EXPECT_NE(duel.find("\"mmr\":null"), std::string::npos);
    EXPECT_NE(Request(port, path).find("\"mmr\":1450"), std::string::npos);
    Config::Update([](auto& c) {
        c.streaming_hide_names = true;
        c.themeAccent = {0, 0.5f, 1, 1};
    },
                   false);
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto reply = Request(port, path);
        return reply.find("#0080ffff") != std::string::npos && reply.find("Fixture Self") == std::string::npos;
    }));
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "other-account");
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto reply = Request(port, historyPath);
        return reply.find("\"history\":[]") != std::string::npos;
    }));
    const auto url = Streaming::SourceUrl(Config::Read(), "127.0.0.1");
    const auto preview = Streaming::PreviewUrl(*state->status, Config::Read());
    ASSERT_FALSE(preview.empty());
    EXPECT_EQ(preview.find(token), std::string::npos);
    const auto start = preview.find("token=") + 6;
    const auto previewToken = preview.substr(start, 64);
    EXPECT_NE(Request(port, "/api/streaming?token=" + previewToken + "&widget=lobby").find("200 OK"), std::string::npos);
    const auto nextPreview = Streaming::PreviewUrl(*state->status, Config::Read());
    EXPECT_NE(nextPreview, preview);
    EXPECT_NE(Request(port, "/api/streaming?token=" + previewToken).find("403 Forbidden"), std::string::npos);
    auto changed = Config::Read();
    changed.streaming_port = port == 65535 ? port - 1 : port + 1;
    EXPECT_EQ(Streaming::ServerState(*state->status, changed), 0);
    EXPECT_TRUE(Streaming::PreviewUrl(*state->status, changed).empty());
    EXPECT_NE(url.find("widget=lobby"), std::string::npos);
    EXPECT_NE(url.find("hideNames=1"), std::string::npos);
    EXPECT_NE(url.find("layout=vertical"), std::string::npos);
    Config::Update([](auto& c) { c.streaming_enabled = false; }, false);
    ASSERT_TRUE(WaitForTestCondition([&] { return state->status->streamingServerState.load() == 0; }));
    asio::ip::tcp::socket socket(io);
    asio::error_code error;
    socket.connect({asio::ip::address_v4::loopback(), port}, error);
    EXPECT_TRUE(error);
}

TEST(StreamingServerTest, LanListenerAcceptsPrivateInterfaceAndLoopbackModeDoesNot) {
    const auto addresses = Streaming::LanAddresses();
    if (addresses.empty()) GTEST_SKIP() << "No private IPv4 interface";
    const auto address = asio::ip::make_address_v4(addresses.front());
    const auto token = Streaming::GenerateToken();
    Streaming::Server server;
    auto provider = [](auto, auto, bool) { return std::string("{\"fixture\":true}"); };
    ASSERT_TRUE(server.Start({false, 0, token}, provider));
    asio::io_context io;
    asio::ip::tcp::socket socket(io);
    asio::error_code error;
    socket.connect({address, server.Port()}, error);
    EXPECT_TRUE(error);
    server.Stop();
    ASSERT_TRUE(server.Start({true, 0, token}, provider));
    asio::ip::tcp::socket lan(io);
    lan.connect({address, server.Port()}, error);
    ASSERT_FALSE(error) << error.message();
    const std::string host = address.to_string() + ":" + std::to_string(server.Port());
    const std::string request = "GET /api/streaming?token=" + token + "&widget=session HTTP/1.1\r\nHost: " + host + "\r\nConnection: close\r\n\r\n";
    asio::write(lan, asio::buffer(request));
    std::string reply;
    asio::read(lan, asio::dynamic_buffer(reply), error);
    EXPECT_NE(reply.find("200 OK"), std::string::npos);
    EXPECT_NE(reply.find("{\"fixture\":true}"), std::string::npos);
    asio::ip::tcp::socket foreignHost(io);
    foreignHost.connect({address, server.Port()});
    const std::string foreignRequest = "GET /api/streaming?token=" + token + " HTTP/1.1\r\nHost: localhost:" +
                                       std::to_string(server.Port()) + "\r\nConnection: close\r\n\r\n";
    asio::write(foreignHost, asio::buffer(foreignRequest));
    std::string foreignReply;
    asio::read(foreignHost, asio::dynamic_buffer(foreignReply), error);
    EXPECT_NE(foreignReply.find("403 Forbidden"), std::string::npos);
    EXPECT_NE(Request(server.Port(), "/api/streaming?widget=session").find("403 Forbidden"), std::string::npos);
}

#include "utils/Env.hpp"
#include <filesystem>
#include <fstream>
#include <thread>
#include <atomic>
#include <mutex>
#include "ui/streaming/StreamingSnapshot.hpp"

TEST(StreamingServerTest, SourceColourOverridesAreValidatedAndEncoded) {
    ConfigData c;
    c.streaming_token = std::string(64, 'a');
    c.streaming_color_bg = "#102030";
    c.streaming_color_text = "#ABCDEF";
    c.streaming_color_accent = "#12&bad";
    const auto url = Streaming::SourceUrl(c, "127.0.0.1");
    EXPECT_NE(url.find("&bg=%23102030"), std::string::npos);
    EXPECT_NE(url.find("&text=%23ABCDEF"), std::string::npos);
    EXPECT_EQ(url.find("&accent="), std::string::npos);
    EXPECT_EQ(url.find('#'), std::string::npos);
    for (const auto& field : Streaming::ColorOverrides())
        (c.*field.value).clear();
    EXPECT_EQ(Streaming::SourceUrl(c, "127.0.0.1").find("&bg="), std::string::npos);
}

TEST(StreamingServerTest, ManualObsCaptureFixture) {
    const auto dir = Env::Get("OMNISTATS_STREAM_CAPTURE_DIR");
    if (!dir || dir->empty()) GTEST_SKIP() << "Manual OBS capture only";
    const auto output = std::filesystem::path(*dir);
    std::filesystem::create_directories(output);
    ConfigData config;
    auto live = std::make_shared<LiveMatchSnapshot>();
    live->myPrimaryId = "Epic|fixture-self";
    live->inMatch = true;
    live->playlistId = 11;
    live->score = {3, 2};
    live->timeSeconds = 134;
    live->currentMatch.goalsSelf = 2;
    live->currentMatch.assistsSelf = 1;
    live->currentMatch.savesSelf = 3;
    live->currentMatch.shotsSelf = 5;
    live->sessionTotals.wins = 12;
    live->sessionTotals.losses = 5;
    LiveMatchStore store;
    LiveMatchStoreTestAccess::Update(store, [&](MatchState& match) {
        match.mmrOwnerPrimaryId = live->myPrimaryId;
        const float values[] = {1619, 1629, 1620, 1630, 1640, 1631, 1641, 1651, 1662, 1672};
        SeedGraphFixtureSeries(match, match.mmrOwnerPrimaryId, "2v2", values, 1609);
    });
    live->sessionGraph = store.GetSnapshot()->sessionGraph;
    const auto player = [&](std::string id, std::string name, int team, int mmr, std::string tier) {
        PlayerData p;
        p.primaryId = id;
        p.name = name;
        p.team = team;
        p.playlists["2v2"] = mmr;
        p.playlistTiers["2v2"] = tier;
        p.playlistMatches["2v2"] = 120;
        p.fetched = true;
        live->roster.emplace(id, p);
    };
    player(live->myPrimaryId, "Player One", 0, 1672, "Grand Champion II Div III");
    player("Steam|fixture-mate", "Player Two", 0, 1658, "Grand Champion II Div II");
    player("Epic|fixture-opp", "Player Three", 1, 1664, "Grand Champion II Div II");
    player("PS4|fixture-opp2", "Player Four", 1, 1592, "Grand Champion I Div IV");
    std::vector<SessionMatchSummary> recent;
    for (int i = 0; i < 10; ++i) {
        SessionMatchSummary m;
        m.matchGuid = "fixture-" + std::to_string(i);
        m.account = live->myPrimaryId;
        m.endedAtUnix = 100 - i;
        m.win = i < 3 || i % 2 == 0;
        live->sessionMatchGuids.push_back(m.matchGuid);
        recent.push_back(m);
    }
    live->finalizedSessionMatches = std::make_shared<const std::vector<SessionMatchSummary>>(
        recent.rbegin(), recent.rend());
    Streaming::SnapshotBuilder builder;
    builder.Observe(live, config);
    Streaming::Server server;
    const auto token = Streaming::GenerateToken();
    std::mutex fixtureMutex;
    std::atomic_uint64_t requests{0}, elapsedMicros{0};
    ASSERT_TRUE(server.Start({false, 0, token}, [&](auto widget, auto playlist, bool hide) {
        const auto start = std::chrono::steady_clock::now();
        std::lock_guard lock(fixtureMutex);
        auto payload = builder.Build(config, recent, widget, playlist, hide);
        Streaming::ApplyProPerks(payload, config, false);
        auto result = payload.dump();
        ++requests;
        elapsedMicros += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
        return result;
    }));

    {
        std::ofstream ready(output / "fixture-url.txt");
        ready << "http://127.0.0.1:" << server.Port() << "/streaming/index.html?token=" << token;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(3);
    bool updated = false;
    while (!std::filesystem::exists(output / "fixture-stop") && std::chrono::steady_clock::now() < deadline) {
        if (!updated && std::filesystem::exists(output / "fixture-refresh")) {
            std::lock_guard lock(fixtureMutex);
            auto changed = std::make_shared<LiveMatchSnapshot>(*live);
            changed->sessionTotals.wins = 13;
            changed->currentMatch.goalsSelf = 3;
            config.themeAccent = {0, 0.5f, 1, 1};
            builder.Observe(changed, config);
            updated = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    server.Stop();
    std::ofstream report(output / "fixture-performance.txt");
    report << "requests=" << requests.load() << "\nmean_provider_microseconds="
           << (requests ? elapsedMicros.load() / requests.load() : 0) << "\n";
}

TEST(StreamingServerTest, RejectsNonGetAndOversizedHeadersAndClosesIdleSockets) {
    using namespace std::chrono_literals;
    Streaming::Server server;
    ASSERT_TRUE(server.Start({false, 0, Streaming::GenerateToken()}, [](auto, auto, bool) { return "{}"; }));
    asio::io_context io;
    const asio::ip::tcp::endpoint endpoint(asio::ip::address_v4::loopback(), server.Port());
    const auto host = "Host: 127.0.0.1:" + std::to_string(server.Port()) + "\r\n";
    auto request = [&](const std::string& message) {
        asio::ip::tcp::socket socket(io);
        socket.connect(endpoint);
        asio::error_code ec;
        asio::write(socket, asio::buffer(message), ec);
        std::string reply;
        asio::read(socket, asio::dynamic_buffer(reply), ec);
        return reply;
    };
    EXPECT_NE(request("POST /api/streaming HTTP/1.1\r\n" + host + "\r\n").find("405 Method Not Allowed"), std::string::npos);
    EXPECT_TRUE(request("GET /api/streaming HTTP/1.1\r\n" + host + "X-Fill: " + std::string(9000, 'a') + "\r\n\r\n").empty());
    asio::ip::tcp::socket idle(io);
    idle.connect(endpoint);
    const auto start = std::chrono::steady_clock::now();
    idle.non_blocking(true);
    bool closed = false;
    while (std::chrono::steady_clock::now() - start < 5s) {
        char byte;
        asio::error_code ec;
        idle.read_some(asio::buffer(&byte, 1), ec);
        if (ec == asio::error::eof || ec == asio::error::connection_reset) {
            closed = true;
            break;
        }
        ASSERT_TRUE(!ec || ec == asio::error::would_block || ec == asio::error::try_again) << ec.message();
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_TRUE(closed);
    EXPECT_GE(std::chrono::steady_clock::now() - start, 2500ms);
}

TEST(StreamingServerTest, PerPeerLimitLeavesOtherConnectionsBounded) {
    using namespace std::chrono_literals;
    Streaming::Server server;
    const auto token = Streaming::GenerateToken();
    ASSERT_TRUE(server.Start({false, 0, token}, [](auto, auto, bool) { return "{}"; }));
    asio::io_context io;
    const asio::ip::tcp::endpoint endpoint(asio::ip::address_v4::loopback(), server.Port());
    std::vector<asio::ip::tcp::socket> held;
    for (int i = 0; i < 32; ++i) {
        held.emplace_back(io);
        held.back().connect(endpoint);
    }
    asio::ip::tcp::socket excess(io);
    excess.connect(endpoint);
    excess.non_blocking(true);
    bool rejected = false;
    const auto deadline = std::chrono::steady_clock::now() + 1500ms;
    while (std::chrono::steady_clock::now() < deadline) {
        char byte;
        asio::error_code ec;
        excess.read_some(asio::buffer(&byte, 1), ec);
        if (ec == asio::error::eof || ec == asio::error::connection_reset) {
            rejected = true;
            break;
        }
        ASSERT_TRUE(!ec || ec == asio::error::would_block || ec == asio::error::try_again) << ec.message();
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_TRUE(rejected);
    held.clear();
    ASSERT_TRUE(WaitForTestCondition([&] { return Request(server.Port(), "/api/streaming?token=" + token).find("200 OK") != std::string::npos; }));
}

TEST(StreamingServerTest, GlobalLimitAcrossDistinctLoopbackPeers) {
    using namespace std::chrono_literals;
    Streaming::Server server;
    const auto token = Streaming::GenerateToken();
    ASSERT_TRUE(server.Start({false, 0, token}, [](auto, auto, bool) { return "{}"; }));
    asio::io_context io;
    const asio::ip::tcp::endpoint destination(asio::ip::address_v4::loopback(), server.Port());
    const auto address = [](int peer) { return asio::ip::make_address_v4("127.0.0." + std::to_string(peer)); };
    for (int peer : {2, 3}) {
        asio::ip::tcp::socket probe(io);
        probe.open(asio::ip::tcp::v4());
        asio::error_code ec;
        probe.bind({address(peer), 0}, ec);
        if (ec) GTEST_SKIP() << "Distinct loopback addresses unavailable: " << ec.message();
        probe.connect(destination, ec);
        if (ec) GTEST_SKIP() << "Distinct loopback routes unavailable: " << ec.message();
        asio::write(probe, asio::buffer(std::string("GET /streaming/index.html HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(server.Port()) + "\r\n\r\n")), ec);
        ASSERT_FALSE(ec);
        std::string response;
        asio::read(probe, asio::dynamic_buffer(response), ec);
        ASSERT_NE(response.find("200 OK"), std::string::npos);
    }
    std::vector<asio::ip::tcp::socket> held;
    for (int peer : {1, 2}) {
        for (int i = 0; i < 32; ++i) {
            held.emplace_back(io);
            auto& socket = held.back();
            socket.open(asio::ip::tcp::v4());
            socket.bind({address(peer), 0});
            socket.connect(destination);
        }
    }
    asio::ip::tcp::socket excess(io);
    excess.open(asio::ip::tcp::v4());
    excess.bind({address(3), 0});
    excess.connect(destination);
    excess.non_blocking(true);
    bool rejected = false;
    const auto deadline = std::chrono::steady_clock::now() + 1500ms;
    while (std::chrono::steady_clock::now() < deadline) {
        char byte;
        asio::error_code ec;
        excess.read_some(asio::buffer(&byte, 1), ec);
        if (ec == asio::error::eof || ec == asio::error::connection_reset) {
            rejected = true;
            break;
        }
        ASSERT_TRUE(!ec || ec == asio::error::would_block || ec == asio::error::try_again) << ec.message();
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_TRUE(rejected);
    held.clear();
    ASSERT_TRUE(WaitForTestCondition([&] { return Request(server.Port(), "/api/streaming?token=" + token).find("200 OK") != std::string::npos; }));
}
