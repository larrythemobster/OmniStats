#include "core/game/SeasonWrapped.hpp"

#include "core/game/MatchAnalytics.hpp"
#include "core/state/MatchCardUrl.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace OmniStats::SeasonWrapped {
    namespace {
        constexpr size_t kMaxJsonBytes = 1200;
        constexpr std::array<std::string_view, 9> kStyleKeys = {
            "pad_thief",
            "air_dog",
            "boost_hoarder",
            "speed_demon",
            "wall_crawler",
            "demo_machine",
            "anchor",
            "ball_chaser",
            "all_rounder",
        };

        std::string Label(std::string_view input, size_t limit, std::string_view fallback = {}) {
            std::string result;
            for (size_t i = 0, count = 0; i < input.size() && count < limit;) {
                const auto byte = static_cast<unsigned char>(input[i]);
                const size_t width = byte < 0x80 ? 1 : byte < 0xC2 ? 0
                                                   : byte < 0xE0   ? 2
                                                   : byte < 0xF0   ? 3
                                                   : byte < 0xF5   ? 4
                                                                   : 0;
                const auto unit = input.substr(i, width);
                if (unit.size() == width && width && byte >= 0x20 && byte != 0x7F && unit != "\xef\xbf\xbd") {
                    bool valid = true;
                    if (width > 1) {
                        const auto second = static_cast<unsigned char>(unit[1]);
                        valid = (byte != 0xE0 || second >= 0xA0) && (byte != 0xED || second < 0xA0) &&
                                (byte != 0xF0 || second >= 0x90) && (byte != 0xF4 || second < 0x90);
                        for (size_t j = 1; valid && j < width; ++j)
                            valid = (static_cast<unsigned char>(unit[j]) & 0xC0) == 0x80;
                    }
                    if (valid) {
                        result.append(unit);
                        i += width;
                        ++count;
                        continue;
                    }
                }
                ++i;
            }
            if (result.find_first_not_of(' ') == std::string::npos) return std::string(fallback);
            return result;
        }
    }

    void StyleSamples::Add(const PlayerAnalytics& player) {
        if (!player.car || !(player.car->sampledSeconds > 0.0f)) return;
        const auto& car = *player.car;
        ++m_matches;
        const int pads = car.bigPads + car.smallPads;
        if (car.padsFromPickupEvents && pads > 0) {
            ++m_padMatches;
            m_stolenShare += static_cast<double>(car.stolenBigPads + car.stolenSmallPads) / pads;
        }
        m_airShare += car.Share(car.airSeconds);
        m_fullBoostShare += car.Share(car.fullBoostSeconds);
        m_boostPerMinute += car.BoostPerMinute();
        m_supersonicShare += car.Share(car.supersonicSeconds);
        m_wallShare += car.Share(car.wallSeconds);
        const double perMinute = 60.0 / car.sampledSeconds;
        m_demosPerMinute += player.demosInflicted * perMinute;
        m_hitsPerMinute += player.hits * perMinute;
        if (player.hits > 0) {
            m_aerialShare += static_cast<double>(player.aerialHits) / player.hits;
            m_defensiveShare += static_cast<double>(player.hitsByThird[0]) / player.hits;
            m_offensiveShare += static_cast<double>(player.hitsByThird[2]) / player.hits;
        }
    }

    Style StyleSamples::Classify() const {
        constexpr int minMatches = 20;
        if (m_matches < minMatches) return Style::AllRounder;
        const double n = m_matches;
        if (m_padMatches >= minMatches && m_stolenShare / m_padMatches >= 0.30) return Style::PadThief;
        if (m_airShare / n >= 0.30 && m_aerialShare / n >= 0.20) return Style::AirDog;
        if (m_fullBoostShare / n >= 0.20 && m_boostPerMinute / n <= 250.0) return Style::BoostHoarder;
        if (m_supersonicShare / n >= 0.22) return Style::SpeedDemon;
        if (m_wallShare / n >= 0.14) return Style::WallCrawler;
        if (m_demosPerMinute / n >= 0.60) return Style::DemoMachine;
        if (m_defensiveShare / n >= 0.55) return Style::Anchor;
        if (m_hitsPerMinute / n >= 14.0 && m_offensiveShare / n >= 0.48) return Style::BallChaser;
        return Style::AllRounder;
    }

    void Totals::AddMatch(bool won, double durationSeconds, std::optional<int> goals, std::optional<int> saves,
                          const MatchAnalytics* analytics, const std::string& playerId) {
        ++m_stats.matches;
        if (won) {
            ++m_stats.wins;
            m_stats.winStreak = std::max(m_stats.winStreak, ++m_streak);
        } else {
            ++m_stats.losses;
            m_streak = 0;
        }
        if (durationSeconds > 0.0)
            m_seconds += durationSeconds;
        else if (analytics && analytics->playSeconds > 0.0f)
            m_seconds += analytics->playSeconds;

        int analyticsGoals = 0;
        int analyticsSaves = 0;
        if (analytics) {
            if (const auto* player = analytics->FindPlayer(playerId)) {
                analyticsGoals = player->StatEvent("Goal");
                analyticsSaves = player->StatEvent("Save") + player->StatEvent("EpicSave") + player->StatEvent("Epic Save");
                m_style.Add(*player);
            }
            int scored = 0;
            for (const auto& goal : analytics->goals) {
                if (goal.scorerId != playerId) continue;
                ++scored;
                if (goal.goalSpeed && *goal.goalSpeed > m_stats.fastestGoal.value_or(0.0) && *goal.goalSpeed <= 1000.0f)
                    m_stats.fastestGoal = *goal.goalSpeed;
            }
            analyticsGoals = std::max(analyticsGoals, scored);
        }
        m_stats.goals += std::max(0, goals.value_or(analyticsGoals));
        m_stats.saves += std::max(0, saves.value_or(analyticsSaves));
    }

    Payload Totals::Finish() && {
        m_stats.hours = std::round(m_seconds / 360.0) / 10.0;
        if (m_stats.fastestGoal)
            m_stats.fastestGoal = std::max(0.1, std::round(*m_stats.fastestGoal * 10.0) / 10.0);
        m_stats.style = m_style.Classify();
        return std::move(m_stats);
    }

    ShareNames Payload::NamesForShare(bool hideNames) const {
        // Wrapped v1 requires nonempty labels, including for an anonymous teammate.
        ShareNames names;
        if (!hideNames) {
            if (name.find_first_not_of(' ') != std::string::npos) names.player = name;
            if (teammate && teammate->name.find_first_not_of(' ') != std::string::npos) names.teammate = teammate->name;
        }
        return names;
    }

    std::string BuildUrl(const Payload& stats, bool hideNames) {
        if (stats.matches <= 0) return {};
        const auto names = stats.NamesForShare(hideNames);
        auto playlists = nlohmann::json::array();
        for (size_t i = 0; i < std::min<size_t>(4, stats.playlists.size()); ++i) {
            const auto& row = stats.playlists[i];
            playlists.push_back({{"pl", Label(row.name, 48)}, {"pk", row.peakMmr}, {"r", Label(row.rank, 48)}});
        }
        nlohmann::json data = {
            {"v", 1},
            {"s", stats.season},
            {"n", Label(names.player, 192, "Player")},
            {"m", stats.matches},
            {"h", stats.hours},
            {"w", stats.wins},
            {"l", stats.losses},
            {"ws", stats.winStreak},
            {"p", std::move(playlists)},
            {"g", stats.goals},
            {"sv", stats.saves},
            {"ps", kStyleKeys[static_cast<size_t>(stats.style)]},
        };
        if (stats.teammate) {
            const auto& mate = *stats.teammate;
            data["bt"] = {{"n", Label(names.teammate, 96, "Teammate")}, {"w", mate.wins}, {"g", mate.games}};
        }
        if (stats.fastestGoal) data["fg"] = *stats.fastestGoal;
        std::string json = data.dump();
        if (json.size() > kMaxJsonBytes && data.erase("bt")) json = data.dump();
        if (json.size() > kMaxJsonBytes && data.erase("fg")) json = data.dump();
        auto& rows = data.at("p").get_ref<nlohmann::json::array_t&>();
        while (json.size() > kMaxJsonBytes && rows.size() > 1) {
            rows.pop_back();
            json = data.dump();
        }
        if (json.size() > kMaxJsonBytes) {
            data["n"] = Label(names.player, 24, "Player");
            json = data.dump();
        }
        return json.size() <= kMaxJsonBytes ? std::string(kWrappedUrl) + MatchCard::Base64UrlEncode(json) : std::string{};
    }

} // namespace OmniStats::SeasonWrapped
