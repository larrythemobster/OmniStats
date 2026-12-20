#include "ui/config/LayoutPresets.hpp"
#include "core/config/Config.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include <algorithm>
#include <initializer_list>
#include <utility>

namespace LayoutPresets {
    namespace {
        using Id = DashboardLayout::WidgetId;
        using Zone = DashboardLayout::Zone;
        using Visibility = OverlayLayout::Visibility;

        DashboardLayout::LayoutConfig Dashboard(Mode mode) {
            auto layout = DashboardLayout::DefaultLayout();
            if (mode == Mode::Custom) return layout;

            for (auto& card : layout.widgets)
                card.zone = Zone::Hidden;
            const auto column = [&](Zone zone, std::initializer_list<Id> widgets) {
                int order = 0;
                for (auto id : widgets) {
                    auto& card = *std::ranges::find(layout.widgets, id, &DashboardLayout::WidgetPlacement::id);
                    card.zone = zone;
                    card.order = order++;
                    if (id == Id::MmrGraph) card.height = 300.0f;
                }
            };
            if (mode == Mode::Competitive) {
                layout.leftColumnWeight = 0.55f;
                column(Zone::Left, {Id::LiveRoster, Id::LobbyRanks});
                column(Zone::Right, {Id::RankProgress, Id::SessionStats, Id::LiveMatchStats});
            } else if (mode == Mode::Analyst) {
                layout.leftColumnWeight = 0.56f;
                column(Zone::Left, {Id::MmrGraph, Id::PreviousGames});
                column(Zone::Right, {Id::SessionStats, Id::StreaksStats, Id::GamemodeBreakdown, Id::LiveMatchStats});
            } else if (mode == Mode::Streamer) {
                layout.leftColumnWeight = 0.5f;
                column(Zone::Left, {Id::SessionStats});
                column(Zone::Right, {Id::StreaksStats});
            } else {
                column(Zone::Left, {Id::SessionStats});
                column(Zone::Right, {Id::LiveMatchStats});
            }
            DashboardLayout::Sanitize(layout);
            return layout;
        }

        OverlayLayout::LayoutConfig Overlay(Mode mode, const ConfigData& config, float width, float height, float dpiScale) {
            if (mode == Mode::Custom) return OverlayLayout::DefaultOverlayLayout();
            OverlayLayout::LayoutConfig layout;
            layout.version = OverlayLayout::kCurrentLayoutVersion;
            const float margin = 16.0f * RmlUiDetail::SanitizedScale(dpiScale);
            const bool paired = mode == Mode::Competitive || mode == Mode::Analyst;
            const float available = paired ? (width - 3.0f * margin) * 0.5f : width - 2.0f * margin;
            const auto stack = [&](const char* name, bool right, std::initializer_list<Id> widgets, Visibility visibility) {
                auto& card = layout.containers.emplace_back();
                card.id = name;
                card.widgets = widgets;
                card.visibility = visibility;
                auto [w, h] = RmlUiDetail::OverlayContainerSize(card, dpiScale, &config);
                if (w > available) {
                    w = std::max(available, RmlUiDetail::OverlayContainerMinSize(card, dpiScale, &config).first);
                    card.w = w / RmlUiDetail::OverlayUiScale(&config);
                }
                card.x = right ? std::max(0.0f, width - w - margin) : margin;
                card.y = std::clamp(height * 0.06f, 0.0f, std::max(0.0f, height - h));
            };
            if (mode == Mode::Competitive) {
                stack("kickoff", true, {Id::LiveRoster, Id::RankProgress},
                      {.mode = Visibility::AfterEvent, .event = Visibility::FirstCountdown, .seconds = 5, .hideDuringReplay = true});
                stack("performance", false, {Id::SessionStats},
                      {.mode = Visibility::AfterEvent, .event = Visibility::MatchEnd, .seconds = 8});
            } else if (mode == Mode::Analyst) {
                const Visibility review{.mode = Visibility::AfterEvent, .event = Visibility::MatchEnd, .seconds = 15};
                stack("results", false, {Id::PreviousGames}, review);
                stack("trends", true, {Id::MmrGraph, Id::GamemodeBreakdown}, review);
            } else if (mode == Mode::Streamer) {
                stack("broadcast", false, {Id::SessionStats, Id::StreaksStats}, {.mode = Visibility::Always});
            } else {
                stack("session", true, {Id::SessionStats}, {.mode = Visibility::KeyHeld});
            }
            return layout;
        }

        template <typename Layout, typename Factory>
        void Switch(Layout& layout, std::shared_ptr<const Profiles<Layout>>& profiles, Mode mode, Factory makeLayout) {
            auto next = profiles ? std::make_shared<Profiles<Layout>>(*profiles) : std::make_shared<Profiles<Layout>>();
            auto& saved = next->saved[static_cast<size_t>(mode)];
            Layout incoming = saved ? *saved : makeLayout();
            saved.reset();
            next->saved[static_cast<size_t>(next->active)] = std::make_shared<const Layout>(std::move(layout));
            next->active = mode;
            layout = std::move(incoming);
            profiles = std::move(next);
        }
    }

    Mode Active(const ConfigData& config, bool dashboard) {
        return dashboard ? Active(config.dashboard_profiles) : Active(config.overlay_profiles);
    }

    std::string_view Current(const ConfigData& config) {
        return kChoices[static_cast<size_t>(Active(config, config.second_monitor_mode))].key;
    }

    bool HidesWidget(const ConfigData& config, Id widget, bool dashboard) {
        return (widget == Id::LiveRoster || widget == Id::LobbyRanks) && Active(config, dashboard) == Mode::Streamer;
    }

    bool Apply(ConfigData& config, std::string_view key, float width, float height, float dpiScale) {
        const auto mode = Parse(key);
        if (!mode || *mode == Active(config, config.second_monitor_mode)) return false;
        if (config.second_monitor_mode) {
            Switch(config.dashboard_layout, config.dashboard_profiles, *mode, [&] { return Dashboard(*mode); });
        } else {
            Switch(config.overlay_layout, config.overlay_profiles, *mode, [&] { return Overlay(*mode, config, width, height, dpiScale); });
        }
        // Leaving a preset must never reveal names in an already running OBS source.
        if (*mode == Mode::Streamer) config.streaming_hide_names = true;
        config.onboarding_layout_chosen = true;
        return true;
    }

    void Reset(ConfigData& config, bool dashboard, float width, float height, float dpiScale) {
        const Mode mode = Active(config, dashboard);
        if (dashboard)
            config.dashboard_layout = Dashboard(mode);
        else
            config.overlay_layout = Overlay(mode, config, width, height, dpiScale);
        if (mode == Mode::Streamer) config.streaming_hide_names = true;
    }
}
