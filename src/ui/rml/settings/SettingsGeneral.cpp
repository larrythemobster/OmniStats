#include "ui/rml/RmlUiPch.hpp"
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

    struct LayoutPreview {
        std::ostringstream map;
        int count = 0;
        void Block(Id id, char groupKey) {
            ++count;
            map << "<div class='layout-block tooltip-host" << (groupKey == 'A' ? " first" : "") << "' data-card='" << WidgetDomId(id) << "'>"
                << "<span>" << groupKey << "</span><div class='tooltip-bubble'>" << Escape(DashboardLayout::GetWidgetDisplayName(id)) << "</div></div>";
        }

        void Dashboard(const ConfigData& config, const SettingsPages::CardLegend& legend) {
            const auto groupKey = [&](Id id) { return legend.keys[static_cast<size_t>(id)]; };
            const auto hasZone = [&](Zone zone) {
                return std::ranges::any_of(config.dashboard_layout.widgets, [&](const auto& item) { return item.zone == zone && groupKey(item.id); });
            };
            const auto stack = [&](Zone zone, float percent) {
                map << "<div class='layout-stack' style='width:" << percent << "%;'>";
                for (const auto& item : config.dashboard_layout.widgets)
                    if (item.zone == zone && groupKey(item.id)) Block(item.id, groupKey(item.id));
                map << "</div>";
            };
            if (hasZone(Zone::Top)) stack(Zone::Top, 100);
            const bool hasLeft = hasZone(Zone::Left), hasRight = hasZone(Zone::Right);
            if (hasLeft || hasRight) {
                const float left = 100 * config.dashboard_layout.leftColumnWeight;
                map << "<div class='layout-columns'>";
                if (hasLeft) stack(Zone::Left, hasRight ? left : 100);
                if (hasRight) stack(Zone::Right, hasLeft ? 100 - left : 100);
                map << "</div>";
            }
            if (hasZone(Zone::Bottom)) stack(Zone::Bottom, 100);
        }

        void Overlay(const ConfigData& config, float width, float height, float dpi, const SettingsPages::CardLegend& legend) {
            map << "<div class='pitch'><div class='halfway'></div><div class='circle'></div>"
                   "<div class='box home'></div><div class='box away'></div></div>";
            struct Stack {
                const OverlayLayout::ContainerConfig& source;
                float w, h;
            };
            // Play clamps off-screen stacks independently. Fit their saved positions here so a small window doesn't hide whole stacks.
            float left = 0, top = 0, right = width, bottom = height;
            std::vector<Stack> stacks;
            stacks.reserve(config.overlay_layout.containers.size());
            OverlayLayout::ContainerConfig enabled;
            const auto groupKey = [&](Id id) { return legend.keys[static_cast<size_t>(id)]; };
            for (const auto& stack : config.overlay_layout.containers) {
                enabled.widgets.clear();
                for (auto id : stack.widgets)
                    if (groupKey(id)) enabled.widgets.push_back(id);
                if (enabled.widgets.empty()) continue;
                enabled.w = stack.w;
                enabled.h = stack.h;
                const auto [w, h] = OverlayContainerSize(enabled, dpi, &config);
                left = std::min(left, stack.x);
                top = std::min(top, stack.y);
                right = std::max(right, stack.x + w);
                bottom = std::max(bottom, stack.y + h);
                stacks.push_back({stack, w, h});
            }
            const float sx = 100 / (right - left), sy = 100 / (bottom - top);
            for (const auto& [stack, w, h] : stacks) {
                map << "<div class='layout-stack' style='left:" << (stack.x - left) * sx << "%;top:" << (stack.y - top) * sy
                    << "%;width:" << w * sx << "%;height:" << h * sy << "%;'>";
                for (auto id : stack.widgets)
                    if (const char key = groupKey(id)) Block(id, key);
                map << "</div>";
            }
        }
    };
}

std::string SettingsPages::RenderGeneral(const ConfigData& config, int width, int height, float dpiScale, bool signedIn) {
    const bool dashboard = config.second_monitor_mode;
    LayoutPreview preview;
    std::ostringstream summary;
    const auto legend = RenderCardLegend(summary, config, signedIn);
    std::string hint;
    if (dashboard) {
        preview.Dashboard(config, legend);
        hint = "Move the dashboard to your other screen.";
    } else {
        preview.Overlay(config, static_cast<float>(std::max(width, 1)), static_cast<float>(std::max(height, 1)), SanitizedScale(dpiScale), legend);
        hint = !legend.keyHeld ? "Show cards over Rocket League." : legend.bindings.empty() ? "Set an overlay shortcut in Controls."
                                                                                            : "Hold " + legend.bindings + " in game.";
    }
    static const std::vector<SelectOption> modes{{"overlay", "In-game overlay"}, {"dashboard", "Second monitor"}};
    std::ostringstream out;
    out << "<div class='quick-setup'><div class='layout-options'>"
        << SelectRow("display_mode", "Display", hint, modes, dashboard ? "dashboard" : "overlay")
        << RenderLayoutPreset(config) << "</div>"
        << "<div class='layout-preview'><div class='layout-map " << (dashboard ? "desk" : "game") << "'>" << preview.map.view() << "</div>"
        << "<div class='row layout-caption'><div class='setting-name grow'>" << preview.count << (preview.count == 1 ? " card" : " cards") << "</div>"
        << Button(dashboard ? "dashboard-edit" : "overlay-edit-toggle", "Position cards", "ghost") << "</div></div></div>"
        << "<div class='layout-summary'>" << summary.view() << "</div>";
    return out.str();
}

std::string SettingsPages::RenderBehavior(const ConfigData& config) {
    std::ostringstream out;
    out << SectionStart("During play")
        << ToggleControl("require_rl_focus", config.second_monitor_mode ? "Hide the dashboard when the game closes" : "Hide the overlay when I switch apps", "", config.require_rl_focus)
        << ToggleControl("show_match_summary", "Show post-match summary", "Shows the result for " + std::to_string(std::clamp(config.match_summary_seconds, 5, 60)) + " seconds.", config.show_match_summary)
        << ToggleControl("show_running_indicator", "Show running indicator", "A small badge shows that OmniStats is running.", config.show_running_indicator)
        << SectionEnd()
        << SectionStart("Startup and updates")
        << ToggleControl("run_on_startup", "Run on Windows startup", "", config.run_on_startup)
        << ToggleControl("enable_auto_updates", "Install updates on startup", "Waits until you're out of a match.", config.enable_auto_updates)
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
