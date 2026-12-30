#include "ui/rml/RmlUiPch.hpp"
#include "ui/config/LayoutPresets.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/rml/settings/SettingsPages.hpp"
#include "ui/window/KeyNames.hpp"

#include <algorithm>
#include <array>
#include <sstream>

using namespace RmlUiDetail;

namespace {
    using Id = DashboardLayout::WidgetId;
    using Zone = DashboardLayout::Zone;

    const char* MapLabel(Id id) {
        switch (id) {
        case Id::LiveRoster:
            return "Roster";
        case Id::LiveMatchStats:
            return "Match";
        case Id::RankProgress:
            return "Rank";
        case Id::LobbyRanks:
            return "Lobby";
        case Id::PreviousGames:
            return "Games";
        case Id::DemoTracker:
            return "K/D";
        case Id::StreaksStats:
            return "Streak";
        case Id::SessionStats:
            return "Session";
        case Id::GamemodeBreakdown:
            return "Modes";
        case Id::MmrGraph:
            return "MMR";
        case Id::Tournaments:
            return "Cup";
        }
        return "";
    }

    struct LayoutPreview {
        bool selectOnly;
        std::ostringstream map;
        int count = 0;
        void Block(Id id, char groupKey, int order = -1) {
            ++count;
            map << "<div class='layout-block' data-action='preview-select' data-card='" << WidgetDomId(id) << "'";
            if (order >= 0) map << " data-order='" << order << "'";
            map << "><div class='layout-face" << (groupKey == 'A' ? " first" : "") << "'><span>" << MapLabel(id)
                << "</span></div><div class='tooltip-bubble'>" << Escape(DashboardLayout::GetWidgetDisplayName(id)) << "</div></div>";
        }

        // Keep each stack together for selection and Undock, without shrinking its buttons to screen coordinates.
        void SelectorStack(size_t cards) {
            map << "class='layout-stack lower' style='flex:1 0 " << std::min<size_t>(cards, 3) * 33 << "%;'>";
        }

        void Dashboard(const ConfigData& config, const SettingsPages::CardLegend& legend) {
            const auto groupKey = [&](Id id) { return legend.keys[static_cast<size_t>(id)]; };
            const auto rows = [&](Zone zone) {
                return std::ranges::count_if(config.dashboard_layout.widgets, [&](const auto& item) { return item.zone == zone && groupKey(item.id); });
            };
            const auto stack = [&](Zone zone, float width, float height, size_t cards) {
                if (selectOnly && !cards) return;
                map << "<div data-zone='" << DashboardLayout::ToConfigString(zone) << "' ";
                if (selectOnly)
                    SelectorStack(cards);
                else
                    map << "class='layout-stack" << (cards ? "" : " empty") << "' style='width:" << width << "%;height:" << height << "%;'>";
                for (const auto& item : config.dashboard_layout.widgets)
                    if (item.zone == zone && groupKey(item.id)) Block(item.id, groupKey(item.id), item.order);
                map << "</div>";
            };
            // Reserve empty drop targets before a drag so the cards don't shift under the pointer.
            const auto top = rows(Zone::Top), bottom = rows(Zone::Bottom);
            const auto left = rows(Zone::Left), right = rows(Zone::Right);
            const float leftWidth = left && !right ? 90.0f : right && !left ? 10.0f
                                                                            : 100 * config.dashboard_layout.leftColumnWeight;
            const auto weight = [](auto items) { return items ? static_cast<float>(items) : 0.5f; };
            const float unit = 100 / (weight(top) + weight(std::max(left, right)) + weight(bottom));
            map << "<div class='layout-map desk" << (selectOnly ? " select-only" : "") << "'>";
            stack(Zone::Top, 100, weight(top) * unit, top);
            if (!selectOnly) map << "<div class='layout-columns' style='height:" << weight(std::max(left, right)) * unit << "%;'>";
            stack(Zone::Left, leftWidth, 100, left);
            stack(Zone::Right, 100 - leftWidth, 100, right);
            if (!selectOnly) map << "</div>";
            stack(Zone::Bottom, 100, weight(bottom) * unit, bottom);
            map << "</div>";
        }

        void Overlay(const ConfigData& config, float width, float height, float dpi, const SettingsPages::CardLegend& legend) {
            const float scale = dpi * OverlayUiScale(&config);
            // Keep the pitch usable on compact settings windows, without changing the stored screen coordinates.
            const float zoom = std::min({1.0f, width / (1280.0f * scale), height / (720.0f * scale)});
            const float playWidth = width / zoom;
            const float playHeight = height / zoom;
            map << "<div class='layout-map game" << (selectOnly ? " select-only" : "") << "' data-width='" << width << "' data-height='" << height << "'>";
            if (!selectOnly)
                map << "<div class='pitch'><div class='halfway'></div><div class='circle'></div>"
                       "<div class='box home'></div><div class='box away'></div></div>"
                       "<div class='overlay-snap-guide vertical'></div><div class='overlay-snap-guide horizontal'></div>";
            const float sx = 100 / width, sy = 100 / height;
            OverlayLayout::ContainerConfig enabled;
            const auto groupKey = [&](Id id) { return legend.keys[static_cast<size_t>(id)]; };
            for (const auto& stack : config.overlay_layout.containers) {
                enabled.widgets.clear();
                for (auto id : stack.widgets)
                    if (groupKey(id)) enabled.widgets.push_back(id);
                if (enabled.widgets.empty()) continue;
                enabled.w = stack.w;
                enabled.h = stack.h;
                auto [w, h] = OverlayContainerSize(enabled, dpi, &config);
                if (enabled.widgets.front() == Id::DemoTracker && enabled.widgets.size() <= 2)
                    h = std::min(h, (enabled.widgets.size() == 1 ? 84.0f : 154.0f) * scale);
                if (enabled.widgets.size() == 1 && enabled.widgets.front() == Id::PreviousGames) h = std::min(h, 310.0f * scale);
                auto [x, y] = OverlayPosition(stack, playWidth, playHeight, w, dpi, config);
                w = std::min(width, w * zoom);
                h = std::min(height, h * zoom);
                if (x != stack.x || y != stack.y) {
                    x *= zoom;
                    y *= zoom;
                }
                x = stack.alignRight ? width - w : std::clamp(x, 0.0f, width - w);
                y = stack.alignBottom ? height - h : std::clamp(y, 0.0f, height - h);
                map << "<div data-container='" << Escape(stack.id) << "' data-width='" << w << "' data-height='" << h
                    << "' data-x='" << x << "' data-y='" << y << "' ";
                if (selectOnly)
                    SelectorStack(enabled.widgets.size());
                else
                    map << "class='layout-stack" << (y + h > height * 0.5f ? " lower" : "") << "' style='left:" << x * sx << "%;top:" << y * sy
                        << "%;width:" << w * sx << "%;height:" << h * sy << "%;'>";
                for (auto id : stack.widgets)
                    if (const char key = groupKey(id)) Block(id, key);
                map << "</div>";
            }
            map << "</div>";
        }

        void Caption(std::ostringstream& out, const ConfigData& config, const SettingsPages::CardLegend& legend, bool signedIn) const {
            const bool dashboard = config.second_monitor_mode;
            std::ostringstream restore;
            int hidden = 0;
            for (size_t i = 0; i < legend.keys.size(); ++i) {
                const auto id = static_cast<Id>(i);
                if (legend.keys[i] || (id == Id::Tournaments && (dashboard || !signedIn)) || LayoutPresets::HidesWidget(config, id, dashboard)) continue;
                ++hidden;
                restore << "<button data-action='preview-restore' data-card='" << WidgetDomId(id) << "'>Show "
                        << Escape(DashboardLayout::GetWidgetDisplayName(id)) << "</button>";
            }
            out << "<div class='layout-caption'><div class='layout-hint setting-help'>"
                << (!count       ? "Open Hidden to show a card."
                    : selectOnly ? "Select a card here. Use Position cards to move it at full size."
                    : dashboard  ? "Drag to reorder. Click for options."
                                 : "Drag to snap. Shift + drag to dock.")
                << "</div><div class='layout-selection'></div>"
                << "<div class='row wrap gap-sm layout-tools'><div class='setting-name grow layout-count'>" << count << (count == 1 ? " card" : " cards") << "</div>"
                << Button(dashboard ? "dashboard-edit" : "overlay-edit-toggle", "Position cards", "ghost");
            if (hidden) out << Button("preview-hidden", "Hidden (" + std::to_string(hidden) + ")");
            out << "</div>";
            if (hidden) out << "<div class='layout-restore'>" << restore.view() << "</div>";
            out << "</div>";
        }
    };
}

std::string SettingsPages::RenderLayoutMap(const ConfigData& config, const CardLegend& legend, int width, int height, float dpiScale, bool signedIn) {
    const float density = SanitizedScale(dpiScale) * SanitizedUiScale(config.ui_scale);
    LayoutPreview preview{.selectOnly = width <= 850.0f * density};
    if (config.second_monitor_mode)
        preview.Dashboard(config, legend);
    else
        preview.Overlay(config, static_cast<float>(std::max(width, 1)), static_cast<float>(std::max(height, 1)), SanitizedScale(dpiScale), legend);
    preview.Caption(preview.map, config, legend, signedIn);
    const auto key = std::hash<std::string_view>{}(preview.map.view());
    return "<div class='layout-preview' data-preview-key='" + std::to_string(key) + "'>" + std::move(preview.map).str() + "</div>";
}

std::string SettingsPages::RenderGeneral(const ConfigData& config, int width, int height, float dpiScale, bool signedIn) {
    const bool dashboard = config.second_monitor_mode;
    std::ostringstream summary;
    const auto legend = RenderCardLegend(summary, config, signedIn, false);
    const std::string hint = dashboard                 ? "Move the dashboard to your other screen."
                             : !legend.keyHeld         ? "Show cards over Rocket League."
                             : legend.bindings.empty() ? "Set an overlay shortcut in Controls."
                                                       : "Hold " + legend.bindings + " in game.";
    static const std::vector<SelectOption> modes{{"overlay", "In-game overlay"}, {"dashboard", "Second monitor"}};
    std::ostringstream out;
    out << "<div class='quick-setup'><div class='layout-options'>"
        << SelectRow("display_mode", "Display", hint, modes, dashboard ? "dashboard" : "overlay")
        << RenderLayoutPreset(config) << "</div>"
        << RenderLayoutMap(config, legend, width, height, dpiScale, signedIn)
        << "</div><div class='layout-summary'>" << summary.view() << "</div>";
    return out.str();
}

std::string SettingsPages::RenderBehavior(const ConfigData& config) {
    std::ostringstream out;
    out << SectionStart("During play")
        << ToggleControl("require_rl_focus", config.second_monitor_mode ? "Hide the dashboard when the game closes" : "Hide the overlay when I switch apps", "", config.require_rl_focus)
        << ToggleControl("show_match_summary", "Show post-match summary", "Keep the result on screen for " + std::to_string(std::clamp(config.match_summary_seconds, 5, 60)) + " seconds.", config.show_match_summary)
        << ToggleControl("show_running_indicator", "Show running indicator", "Display a small badge while OmniStats is running.", config.show_running_indicator)
        << SectionEnd()
        << SectionStart("Startup and updates")
        << ToggleControl("run_on_startup", "Run on Windows startup", "", config.run_on_startup)
        << ToggleControl("enable_auto_updates", "Install updates on startup", "If you're playing, updates wait until the match ends.", config.enable_auto_updates)
        << SectionEnd();
    return out.str();
}

std::string SettingsPages::RenderSeasons(const ConfigData& config) {
    std::ostringstream out;
    out << SectionStart("Seasons")
        << ToggleControl("show_season_countdown", "Season countdown", "Shows time left in the dashboard top bar.", config.show_season_countdown)
        << SelectRow("season_reminder_days", "End-of-season reminder", "A short note between matches when the season is almost over.",
                     {{"0", "Off"}, {"3", "3 days before"}, {"7", "7 days before"}, {"14", "14 days before"}}, std::to_string(config.season_reminder_days))
        << ToggleControl("season_reward_reminders", "Remind me about rewards", "Only when you still need wins for your season rewards.", config.season_reward_reminders)
        << ToggleControl("show_season_recap", "Season recap", "Opens your final season card when the new season starts.", config.show_season_recap)
        << ToggleControl("group_history_by_season", "Group history by season", "Adds season filters to match history.", config.group_history_by_season)
        << SectionEnd();
    return out.str();
}

std::vector<SelectOption> RmlUiController::IdentityOptions() const {
    std::vector<SelectOption> options = {{"", "Auto-detect"}};
    std::set<std::string> seen;
    const auto selectableIdentity = [&](const std::string& id) {
        return !id.empty() && (id.rfind("Unknown|", 0) != 0 || id == m_config.last_primary_id);
    };
    for (const auto& id : m_config.known_primary_ids)
        if (selectableIdentity(id)) seen.insert(id);
    for (const auto& [id, p] : m_snap.live->roster)
        if (selectableIdentity(id)) seen.insert(id);
    std::unordered_map<std::string, std::string> savedNames;
    if (m_accountsService) {
        const auto accounts = m_accountsService->GetSnapshot();
        for (const auto& account : accounts.accounts)
            if (!account.record.lastKnownName.empty())
                savedNames.emplace(account.record.primaryId, account.record.lastKnownName);
        for (const auto& candidate : m_accountsService->ImportCandidates())
            if (!candidate.lastKnownName.empty())
                savedNames.emplace(candidate.identity.primaryId, candidate.lastKnownName);
    }
    for (const auto& id : seen) {
        std::string label = id;
        if (auto it = m_snap.live->roster.find(id); it != m_snap.live->roster.end() && !it->second.name.empty()) {
            label = it->second.name;
        } else if (const auto identity = TrackedAccounts::FromPrimaryId(id)) {
            if (auto name = savedNames.find(identity->primaryId); name != savedNames.end())
                label = name->second;
        }
        options.push_back({id, std::move(label)});
    }
    return options;
}
