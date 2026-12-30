#include <gtest/gtest.h>

#include "core/game/MatchAnalytics.hpp"
#include "core/game/SeasonWrapped.hpp"
#include "core/state/MatchCardUrl.hpp"

#include <utility>

namespace {
    using namespace OmniStats::SeasonWrapped;

    constexpr std::string_view kFixture = R"({"bt":{"g":80,"n":"Teammate","w":48},"fg":131.4,"g":203,"h":61.5,"l":181,"m":412,"n":"PlayerName","p":[{"pk":1512,"pl":"2v2","r":"Champion III Div 2"}],"ps":"pad_thief","s":24,"sv":288,"v":1,"w":231,"ws":9})";

    Payload Fixture() {
        return {.season = 24, .name = "PlayerName", .matches = 412, .hours = 61.5, .wins = 231, .losses = 181, .winStreak = 9, .playlists = {{"2v2", 1512, "Champion III Div 2"}}, .teammate = Teammate{"Teammate", 48, 80}, .goals = 203, .saves = 288, .fastestGoal = 131.4, .style = Style::PadThief};
    }

    std::string Rockets(size_t count) {
        std::string text;
        for (size_t i = 0; i < count; ++i)
            text += "\xf0\x9f\x9a\x80";
        return text;
    }

    nlohmann::json DecodeNamed(const Payload& stats) {
        const auto url = BuildUrl(stats, /*hideNames=*/false);
        EXPECT_TRUE(url.starts_with(kWrappedUrl));
        if (!url.starts_with(kWrappedUrl)) return nullptr;
        const auto json = OmniStats::MatchCard::Base64UrlDecode(std::string_view(url).substr(kWrappedUrl.size()));
        EXPECT_LE(json.size(), 1200u);
        return nlohmann::json::parse(json);
    }

    TEST(SeasonWrappedTest, DefaultLinkReplacesBothNamesWithoutChangingPrivateStats) {
        auto stats = Fixture();
        stats.teammate->name = "FictionalFriend";
        const auto url = BuildUrl(stats);
        ASSERT_TRUE(url.starts_with(kWrappedUrl));
        const auto decoded = OmniStats::MatchCard::Base64UrlDecode(std::string_view(url).substr(kWrappedUrl.size()));
        EXPECT_EQ(decoded.find(stats.name), std::string::npos);
        EXPECT_EQ(decoded.find(stats.teammate->name), std::string::npos);
        const auto json = nlohmann::json::parse(decoded);
        EXPECT_EQ(json["n"], "Player");
        EXPECT_EQ(json["bt"], nlohmann::json({{"n", "Teammate"}, {"w", 48}, {"g", 80}}));
        const auto named = DecodeNamed(stats);
        EXPECT_EQ(named["n"], "PlayerName");
        EXPECT_EQ(named["bt"]["n"], "FictionalFriend");
    }

    TEST(SeasonWrappedTest, EncodesCompactBase64UrlFixture) {
        auto stats = Fixture();
        const auto url = BuildUrl(stats, /*hideNames=*/false);
        ASSERT_TRUE(url.starts_with(kWrappedUrl));
        const auto data = std::string_view(url).substr(kWrappedUrl.size());
        EXPECT_EQ(data.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"), std::string_view::npos);
        EXPECT_EQ(OmniStats::MatchCard::Base64UrlDecode(data), kFixture);
        stats.name = Rockets(1) + "\"quoted\"";
        EXPECT_EQ(DecodeNamed(stats)["n"], stats.name);
    }

    TEST(SeasonWrappedTest, DropsOptionalFieldsInOrderBeforeRemovingPlaylists) {
        auto stats = Fixture();
        stats.name = Rockets(192);
        stats.teammate->name = Rockets(96);
        auto json = DecodeNamed(stats);
        EXPECT_FALSE(json.contains("bt"));
        EXPECT_EQ(json["fg"], 131.4);
        EXPECT_EQ(json["n"], stats.name);

        stats.name = Rockets(190);
        stats.playlists.clear();
        for (int i = 0; i < 4; ++i)
            stats.playlists.push_back({std::to_string(i) + Rockets(7), 1512, Rockets(7)});
        json = DecodeNamed(stats);
        EXPECT_FALSE(json.contains("bt"));
        EXPECT_FALSE(json.contains("fg"));
        EXPECT_EQ(json["p"].size(), 4u);
        EXPECT_EQ(json["n"], stats.name);

        stats.name = Rockets(192);
        json = DecodeNamed(stats);
        ASSERT_EQ(json["p"].size(), 3u);
        EXPECT_EQ(json["p"].back()["pl"], stats.playlists[2].name);
        EXPECT_EQ(json["n"], stats.name);
    }

    TEST(SeasonWrappedTest, ClipsNameByCodePointOnlyIfTheLastPlaylistDoesNotFit) {
        auto stats = Fixture();
        stats.name = Rockets(192);
        stats.playlists = {{Rockets(48), 1512, Rockets(48)}};
        const auto json = DecodeNamed(stats);
        EXPECT_EQ(json["n"], Rockets(24));
        EXPECT_EQ(json["p"].front()["pl"], stats.playlists[0].name);
        EXPECT_EQ(json["p"].front()["r"], stats.playlists[0].rank);
    }

    TEST(SeasonWrappedTest, ClassifiesSeasonAveragesInStablePriorityOrder) {
        const auto sample = [] {
            PlayerAnalytics p;
            p.car = CarTelemetry{.sampledSeconds = 300, .boostUsed = 1600};
            p.hits = 50;
            p.hitsByThird = {18, 16, 16};
            return p;
        };
        auto p = sample();
        p.car->airSeconds = 120;
        p.aerialHits = 20;
        p.car->padsFromPickupEvents = true;
        p.car->smallPads = 40;
        p.car->stolenSmallPads = 15;
        const auto classify = [](const PlayerAnalytics& player, int count) {
            StyleSamples totals;
            totals.Add(PlayerAnalytics{});
            for (int i = 0; i < count; ++i)
                totals.Add(player);
            return totals.Classify();
        };
        EXPECT_EQ(classify(p, 19), Style::AllRounder);
        EXPECT_EQ(classify(p, 20), Style::PadThief);
        p.car->padsFromPickupEvents = false;
        EXPECT_EQ(classify(p, 20), Style::AirDog);
        p.aerialHits = 0;
        EXPECT_EQ(classify(p, 20), Style::AllRounder);
        p = sample();
        p.car->fullBoostSeconds = 75;
        p.car->boostUsed = 1000;
        EXPECT_EQ(classify(p, 20), Style::BoostHoarder);
        p.car->boostUsed = 1600;
        p.car->supersonicSeconds = 90;
        EXPECT_EQ(classify(p, 20), Style::SpeedDemon);
        p.car->supersonicSeconds = 0;
        p.car->wallSeconds = 50;
        EXPECT_EQ(classify(p, 20), Style::WallCrawler);
        p.car->wallSeconds = 0;
        p.demosInflicted = 4;
        EXPECT_EQ(classify(p, 20), Style::DemoMachine);
        p.demosInflicted = 0;
        p.hitsByThird = {30, 10, 10};
        EXPECT_EQ(classify(p, 20), Style::Anchor);
        p.hits = 80;
        p.hitsByThird = {15, 15, 50};
        EXPECT_EQ(classify(p, 20), Style::BallChaser);

        StyleSamples mixed;
        for (int i = 0; i < 19; ++i)
            mixed.Add(sample());
        mixed.Add(p);
        EXPECT_EQ(mixed.Classify(), Style::AllRounder);
    }

    TEST(SeasonWrappedTest, AggregatesScoreboardsAndUsesOnlyThePlayersGoalSpeed) {
        EXPECT_TRUE(BuildUrl(Totals{}.Finish()).empty());
        const std::string playerId = "Steam|player";
        Totals totals;
        totals.AddMatch(true, 360.0, 2, 3, nullptr, playerId);
        totals.AddMatch(false, 360.0, std::nullopt, std::nullopt, nullptr, playerId);
        MatchAnalytics analytics;
        analytics.playSeconds = 360;
        analytics.players.push_back({.primaryId = playerId, .statEvents = {{"Save", 1}, {"EpicSave", 2}}});
        analytics.goals = {{.scorerId = playerId, .goalSpeed = 94.29f, .lastTouchSpeed = 110.0f},
                           {.scorerId = playerId, .lastTouchSpeed = 155.0f},
                           {.scorerId = "Steam|teammate", .goalSpeed = 191.0f}};
        totals.AddMatch(true, 0.0, std::nullopt, std::nullopt, &analytics, playerId);
        totals.AddMatch(true, 360.0, 0, 0, &analytics, playerId);
        const auto wrapped = std::move(totals).Finish();
        EXPECT_EQ(wrapped.matches, 4);
        EXPECT_EQ(wrapped.wins, 3);
        EXPECT_EQ(wrapped.losses, 1);
        EXPECT_EQ(wrapped.winStreak, 2);
        EXPECT_DOUBLE_EQ(wrapped.hours, 0.4);
        EXPECT_EQ(wrapped.goals, 4);
        EXPECT_EQ(wrapped.saves, 6);
        ASSERT_TRUE(wrapped.fastestGoal);
        EXPECT_DOUBLE_EQ(*wrapped.fastestGoal, 94.3);
        EXPECT_EQ(wrapped.style, Style::AllRounder);
    }
}
