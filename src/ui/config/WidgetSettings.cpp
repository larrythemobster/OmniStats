#include "ui/config/WidgetSettings.hpp"
#include <algorithm>

namespace WidgetSettings {
    namespace {
        bool ConfigData::* LegacyFlag(DashboardLayout::WidgetId widget) {
            using Id = DashboardLayout::WidgetId;
            switch (widget) {
            case Id::LiveRoster:
                return &ConfigData::second_monitor_show_roster;
            case Id::SessionStats:
                return &ConfigData::second_monitor_show_session;
            case Id::LobbyRanks:
                return &ConfigData::show_lobby_ranks_overlay;
            case Id::DemoTracker:
                return &ConfigData::show_demo_tracker_overlay;
            case Id::RankProgress:
                return &ConfigData::show_rank_progress;
            case Id::PreviousGames:
                return &ConfigData::show_previous_games_summary;
            case Id::StreaksStats:
                return &ConfigData::show_streaks_stats;
            case Id::GamemodeBreakdown:
                return &ConfigData::show_gamemode_breakdown;
            case Id::Tournaments:
                return &ConfigData::show_tournaments;
            default:
                return nullptr;
            }
        }

        bool UsesLegacyFlag(const ConfigData& config, DashboardLayout::WidgetId widget, bool dashboard) {
            // Only the tournament setting also controls a non-card surface, the dashboard top bar.
            return widget == DashboardLayout::WidgetId::Tournaments || LayoutPresets::Active(config, dashboard) == LayoutPresets::Mode::Custom;
        }

        bool Allowed(const ConfigData& c, DashboardLayout::WidgetId widget, bool dashboard) {
            using Id = DashboardLayout::WidgetId;
            if (LayoutPresets::HidesWidget(c, widget, dashboard)) return false;
            if (dashboard && widget == Id::Tournaments) return false;
            if (!UsesLegacyFlag(c, widget, dashboard)) return true;
            if (!dashboard && (widget == Id::LiveRoster || widget == Id::SessionStats)) return true;
            const auto flag = LegacyFlag(widget);
            return !flag || c.*flag;
        }
        void EnableLegacyFlag(ConfigData& c, DashboardLayout::WidgetId widget) {
            if (const auto flag = LegacyFlag(widget)) c.*flag = true;
        }
    }
    bool Enabled(const ConfigData& config, DashboardLayout::WidgetId widget, bool dashboard) {
        if (!Allowed(config, widget, dashboard)) return false;
        if (dashboard) {
            for (const auto& placement : config.dashboard_layout.widgets)
                if (placement.id == widget) return placement.zone != DashboardLayout::Zone::Hidden && placement.enabled;
            return false;
        }
        if (std::find(config.overlay_layout.disabledWidgets.begin(), config.overlay_layout.disabledWidgets.end(), widget) != config.overlay_layout.disabledWidgets.end()) return false;
        for (const auto& container : config.overlay_layout.containers)
            if (std::find(container.widgets.begin(), container.widgets.end(), widget) != container.widgets.end()) return true;
        return false;
    }
    void SetEnabled(ConfigData& config, DashboardLayout::WidgetId widget, bool dashboard, bool enabled, float width, float height) {
        if (LayoutPresets::HidesWidget(config, widget, dashboard)) return;
        if (enabled && UsesLegacyFlag(config, widget, dashboard)) EnableLegacyFlag(config, widget);
        if (dashboard) {
            DashboardLayout::Sanitize(config.dashboard_layout);
            for (auto& placement : config.dashboard_layout.widgets) {
                if (placement.id != widget) continue;
                placement.enabled = enabled;
                if (enabled && placement.zone == DashboardLayout::Zone::Hidden) {
                    placement.zone = DashboardLayout::Zone::Right;
                    placement.order = static_cast<int>(config.dashboard_layout.widgets.size());
                }
            }
            DashboardLayout::Sanitize(config.dashboard_layout);
            return;
        }
        auto& disabled = config.overlay_layout.disabledWidgets;
        std::erase(disabled, widget);
        if (!enabled) {
            disabled.push_back(widget);
            return;
        }
        for (const auto& container : config.overlay_layout.containers)
            if (std::find(container.widgets.begin(), container.widgets.end(), widget) != container.widgets.end()) return;
        OverlayLayout::ContainerConfig container;
        container.id = "card_" + std::string(DashboardLayout::ToConfigString(widget));
        container.x = std::max(12.0f, (width - 340.0f) * 0.5f);
        container.y = std::max(12.0f, height * 0.25f);
        container.widgets = {widget};
        container.visibility.mode = OverlayLayout::Visibility::Always;
        config.overlay_layout.containers.push_back(std::move(container));
        OverlayLayout::Sanitize(config.overlay_layout);
    }
}
