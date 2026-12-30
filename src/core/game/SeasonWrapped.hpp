#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct MatchAnalytics;
struct PlayerAnalytics;

namespace OmniStats::SeasonWrapped {

    enum class Style { PadThief,
                       AirDog,
                       BoostHoarder,
                       SpeedDemon,
                       WallCrawler,
                       DemoMachine,
                       Anchor,
                       BallChaser,
                       AllRounder };

    struct Playlist {
        std::string name;
        int peakMmr = 0;
        std::string rank;
    };

    struct Teammate {
        std::string name;
        int wins = 0;
        int games = 0;
    };

    struct ShareNames {
        std::string_view player = "Player";
        std::string_view teammate = "Teammate";
    };

    struct Payload {
        int season = 0;
        std::string name;
        int matches = 0;
        double hours = 0.0;
        int wins = 0;
        int losses = 0;
        int winStreak = 0;
        std::vector<Playlist> playlists;
        std::optional<Teammate> teammate;
        int goals = 0;
        int saves = 0;
        std::optional<double> fastestGoal;
        Style style = Style::AllRounder;

        ShareNames NamesForShare(bool hideNames) const;
    };

    class StyleSamples {
      public:
        void Add(const PlayerAnalytics& player);
        Style Classify() const;

      private:
        int m_matches = 0;
        int m_padMatches = 0;
        double m_stolenShare = 0;
        double m_airShare = 0;
        double m_aerialShare = 0;
        double m_fullBoostShare = 0;
        double m_boostPerMinute = 0;
        double m_supersonicShare = 0;
        double m_wallShare = 0;
        double m_demosPerMinute = 0;
        double m_defensiveShare = 0;
        double m_hitsPerMinute = 0;
        double m_offensiveShare = 0;
    };

    class Totals {
      public:
        void AddMatch(bool won, double durationSeconds, std::optional<int> goals, std::optional<int> saves,
                      const MatchAnalytics* analytics, const std::string& playerId);
        Payload Finish() &&;

      private:
        Payload m_stats;
        StyleSamples m_style;
        double m_seconds = 0;
        int m_streak = 0;
    };

    inline constexpr std::string_view kWrappedUrl = "https://omnistats.org/wrapped/1.";
    std::string BuildUrl(const Payload& stats, bool hideNames = true);

} // namespace OmniStats::SeasonWrapped
