#include "ui/config/DashboardLayoutConfig.hpp"
#include <algorithm>
#include <cmath>
#include <array>
#include <string_view>
#include <utility>
#include <map>

namespace DashboardLayout {

    float GraphHeight(float height) {
        return std::isfinite(height) && height > 0.0f ? std::clamp(height, 190.0f, 720.0f) : 220.0f;
    }

    LayoutConfig DefaultLayout() {
        return {
            .version = kLayoutVersion,
            .leftColumnWeight = 0.48f,
            .widgets = {
                {WidgetId::LiveRoster, Zone::Left, 0, 0.0f, false},
                {WidgetId::LiveMatchStats, Zone::Left, 1, 0.0f, false},
                {WidgetId::PreviousGames, Zone::Left, 2, 0.0f, false},
                {WidgetId::SessionStats, Zone::Right, 0, 0.0f, false},
                {WidgetId::StreaksStats, Zone::Right, 1, 0.0f, false},
                {WidgetId::RankProgress, Zone::Right, 2, 0.0f, false},
                {WidgetId::MmrGraph, Zone::Right, 3, 220.0f, false},
                {WidgetId::DemoTracker, Zone::Right, 4, 0.0f, false},
                {WidgetId::LobbyRanks, Zone::Right, 5, 0.0f, false},
                {WidgetId::GamemodeBreakdown, Zone::Hidden, 0, 0.0f, false},
            }};
    }

    void Sanitize(LayoutConfig& layout) {
        if (layout.version < kLayoutVersion) layout.version = kLayoutVersion;
        layout.leftColumnWeight = std::clamp(layout.leftColumnWeight, 0.25f, 0.75f);

        // Ensure all widgets are present
        std::vector<WidgetId> allIds = {
            WidgetId::LiveRoster,
            WidgetId::LiveMatchStats,
            WidgetId::SessionStats,
            WidgetId::RankProgress,
            WidgetId::MmrGraph,
            WidgetId::StreaksStats,
            WidgetId::GamemodeBreakdown,
            WidgetId::LobbyRanks,
            WidgetId::DemoTracker,
            WidgetId::PreviousGames};
        std::vector<WidgetPlacement> validWidgets;
        for (const auto& id : allIds) {
            bool found = false;
            for (const auto& w : layout.widgets) {
                if (w.id == id) {
                    auto placement = w;
                    if (id == WidgetId::MmrGraph) placement.height = GraphHeight(placement.height);
                    validWidgets.push_back(placement);
                    found = true;
                    break;
                }
            }
            if (!found) {
                // Add missing with default placement
                LayoutConfig def = DefaultLayout();
                for (const auto& dw : def.widgets) {
                    if (dw.id == id) {
                        validWidgets.push_back(dw);
                        break;
                    }
                }
            }
        }

        layout.widgets = validWidgets;

        // Sort by zone and order
        std::stable_sort(layout.widgets.begin(), layout.widgets.end(), [](const WidgetPlacement& a, const WidgetPlacement& b) {
            if (a.zone != b.zone) return static_cast<int>(a.zone) < static_cast<int>(b.zone);
            return a.order < b.order;
        });

        // Re-number order to be continuous
        std::map<Zone, int> counters;
        for (auto& w : layout.widgets) {
            w.order = counters[w.zone]++;
        }
    }

    namespace {
        struct WidgetNames {
            WidgetId id;
            const char* config;
            const char* dom;
            const char* label;
        };

        constexpr std::array kWidgetNames{
            WidgetNames{WidgetId::LiveRoster, "live_roster", "live-roster", "Live Match & Roster"},
            WidgetNames{WidgetId::LiveMatchStats, "live_match_stats", "live-match", "Live Match Stats"},
            WidgetNames{WidgetId::SessionStats, "session_stats", "session", "Session Stats"},
            WidgetNames{WidgetId::MmrGraph, "mmr_graph", "mmr-graph", "MMR Graph"},
            WidgetNames{WidgetId::StreaksStats, "streaks_stats", "streaks", "Streaks & Stats"},
            WidgetNames{WidgetId::GamemodeBreakdown, "gamemode_breakdown", "gamemodes", "Gamemode Breakdown"},
            WidgetNames{WidgetId::LobbyRanks, "lobby_ranks", "lobby-ranks", "Lobby Ranks"},
            WidgetNames{WidgetId::DemoTracker, "demo_tracker", "demos", "Demolition Tracker"},
            WidgetNames{WidgetId::PreviousGames, "previous_games", "previous-games", "Previous Games"},
            WidgetNames{WidgetId::RankProgress, "rank_progress", "rank-progress", "Rank Progress"},
            WidgetNames{WidgetId::Tournaments, "tournaments", "tournaments", "Tournaments"},
        };

        constexpr std::array kZoneNames{
            std::pair{Zone::Left, "left"},
            std::pair{Zone::Right, "right"},
            std::pair{Zone::Bottom, "bottom"},
            std::pair{Zone::Hidden, "hidden"},
            std::pair{Zone::Top, "top"},
        };

        const WidgetNames* FindWidget(WidgetId id) {
            const auto it = std::find_if(kWidgetNames.begin(), kWidgetNames.end(), [id](const auto& names) { return names.id == id; });
            return it == kWidgetNames.end() ? nullptr : &*it;
        }

        WidgetId FindWidget(std::string_view value, const char* WidgetNames::* member) {
            for (const auto& names : kWidgetNames)
                if (value == names.*member) return names.id;
            return WidgetId::LiveRoster;
        }
    }

    const char* ToConfigString(WidgetId id) {
        if (const auto* names = FindWidget(id)) return names->config;
        return "unknown";
    }

    const char* ToDomString(WidgetId id) {
        if (const auto* names = FindWidget(id)) return names->dom;
        return "live-roster";
    }

    const char* GetWidgetDisplayName(WidgetId id) {
        if (const auto* names = FindWidget(id)) return names->label;
        return "Unknown Widget";
    }

    WidgetId WidgetIdFromConfigString(const std::string& value) {
        return FindWidget(value, &WidgetNames::config);
    }

    WidgetId WidgetIdFromDomString(const std::string& value) {
        return FindWidget(value, &WidgetNames::dom);
    }

    const char* ToConfigString(Zone zone) {
        for (const auto& [id, name] : kZoneNames)
            if (id == zone) return name;
        return "unknown";
    }

    Zone ZoneFromConfigString(const std::string& value) {
        for (const auto& [id, name] : kZoneNames)
            if (value == name) return id;
        return Zone::Left;
    }

} // namespace DashboardLayout
