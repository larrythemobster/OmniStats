#include "ui/rml/RmlUiPch.hpp"
#include "ui/config/LayoutPresets.hpp"
#include "ui/config/WidgetSettings.hpp"
#include "core/tournaments/TournamentSchedule.hpp"
#include "network/api/AccountClient.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include "ui/rml/settings/SettingsPages.hpp"
#include <commdlg.h>

#include "core/config/AppVersion.hpp"
#include "utils/Storage.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "database/DatabaseManager.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include <string>
#include <vector>
#include "ui/Formatting.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/backend/RmlInputWin32.hpp"
#include "ui/rml/widgets/RmlMmrGraphLines.hpp"

#include "ui/rml/controller/RmlUiHelpers.hpp"

using namespace RmlUiDetail;

std::string SettingsPages::OverlayBindings(const ConfigData& config) {
    std::string bindings;
    if (config.key_overlay > 0) bindings = GetKeyDisplayName(config.key_overlay);
    if ((config.gamepad_overlay_raw ? config.gamepad_overlay_raw_button : config.gamepad_overlay) >= 0) {
        if (!bindings.empty()) bindings += " or ";
        bindings += GamepadBindName(config.gamepad_overlay, config.gamepad_overlay_raw, config.gamepad_overlay_raw_button);
    }
    return bindings;
}

namespace {
    using CardId = DashboardLayout::WidgetId;
    using Visibility = OverlayLayout::Visibility;

    constexpr std::array kCards{
        CardId::LiveRoster, CardId::LiveMatchStats, CardId::SessionStats, CardId::RankProgress,
        CardId::MmrGraph, CardId::PreviousGames, CardId::LobbyRanks, CardId::DemoTracker,
        CardId::StreaksStats, CardId::GamemodeBreakdown, CardId::Tournaments};

    const char* CardName(CardId id) {
        return id == CardId::Tournaments ? "Tournament countdown" : DashboardLayout::GetWidgetDisplayName(id);
    }

    const char* PresetHelp(LayoutPresets::Mode mode, bool dashboard) {
        using Mode = LayoutPresets::Mode;
        switch (mode) {
        case Mode::Competitive:
            return dashboard ? "For tracking ranks and match stats." : "For quick checks at kickoff and after matches.";
        case Mode::Analyst:
            return "For reviewing results and rating trends.";
        case Mode::Streamer:
            return "Keeps roster and lobby cards off screen. No server starts.";
        case Mode::Minimal:
            return dashboard ? "For a smaller set of match and session stats." : "For checking stats on demand.";
        case Mode::Custom:
            return "Each preset saves its own layout.";
        }
        return "";
    }

    bool CanShowDuringReplay(const Visibility& vis) {
        return vis.mode != Visibility::MenusOnly || vis.alsoWhileKeyHeld;
    }

    const auto& EventOptions() {
        static const auto events = OverlayVisibilityEventOptions();
        return events;
    }

    struct CardTrigger {
        std::string label;
        std::string detail;
        bool held = false;

        bool operator==(const CardTrigger&) const = default;
    };

    std::string PageHelp(const ConfigData& config, CardId id) {
        const auto page = LayoutPresets::PageFor(config, id);
        if (page == LayoutPresets::OverlayPage::Both) return {};
        std::string expand;
        if (config.key_expand > 0) expand = GetKeyDisplayName(config.key_expand);
        if ((config.gamepad_expand_raw ? config.gamepad_expand_raw_button : config.gamepad_expand) >= 0) {
            if (!expand.empty()) expand += " or ";
            expand += GamepadBindName(config.gamepad_expand, config.gamepad_expand_raw, config.gamepad_expand_raw_button);
        }
        return page == LayoutPresets::OverlayPage::Details
                   ? "While holding, press " + expand + " for details."
                   : "Press " + expand + " to switch between roster and details.";
    }

    CardTrigger VisibilitySummary(const Visibility& vis, const std::string& bindings) {
        CardTrigger trigger;
        switch (vis.mode) {
        case Visibility::Always:
            trigger.label = "Always";
            break;
        case Visibility::KeyHeld:
            trigger.held = true;
            trigger.label = bindings.empty() ? "No shortcut set" : "Hold " + bindings;
            if (bindings.empty()) trigger.detail = "Set Show overlay in Controls.";
            break;
        case Visibility::AlwaysInMatch:
            trigger.label = "In matches";
            break;
        case Visibility::MenusOnly:
            trigger.label = "In menus";
            break;
        case Visibility::AfterEvent: {
            const auto event = std::ranges::find(EventOptions(), OverlayLayout::ToConfigString(vis.event), &SelectOption::value);
            trigger.label = event->label + " for " + std::to_string(vis.seconds) + "s";
            break;
        }
        }
        if (vis.mode != Visibility::KeyHeld && vis.mode != Visibility::Always && vis.alsoWhileKeyHeld && !bindings.empty())
            trigger.detail = "Also while holding " + bindings;
        if (vis.hideDuringReplay && CanShowDuringReplay(vis)) {
            if (!trigger.detail.empty()) trigger.detail += " · ";
            trigger.detail += "Hidden during goal replays";
        }
        return trigger;
    }

    void RenderField(std::ostringstream& out, std::string_view key, std::string_view label, bool checked) {
        out << "<label class='setting-row stat-field'>" << ToggleSwitch(key, checked)
            << "<span class='setting-name'>" << Escape(label) << "</span></label>";
    }

    void RenderSessionFields(std::ostringstream& out, const ConfigData& config, bool expanded) {
        struct Field {
            const char* key;
            const char* label;
            bool selected;
        };
        const Field fields[] = {
            {"show_session_record", "Record", config.show_session_record},
            {"show_session_mmr_change", "MMR change", config.show_session_mmr_change},
            {"show_session_goals", "Goals", config.show_session_goals},
            {"show_session_assists", "Assists", config.show_session_assists},
            {"show_session_saves", "Saves", config.show_session_saves},
            {"show_session_goal_participation", "Goal participation", config.show_session_goal_participation},
            {"show_session_demos", "Demos", config.show_session_demos},
            {"show_session_boost", "Boost", config.show_session_boost},
        };
        std::string summary;
        if (!expanded) {
            for (const auto& field : fields) {
                if (!field.selected) continue;
                if (!summary.empty()) summary += " · ";
                summary += field.label;
            }
            if (summary.empty()) summary = "No optional stats selected.";
        }
        out << ActionRow("Stats to show", summary, Button("settings-group:session-fields", expanded ? "Hide options" : "Choose stats", "ghost"));
        if (!expanded) return;
        out << "<div class='row wrap stat-fields fold-options' id='options-session-fields'>";
        for (const auto& field : fields)
            RenderField(out, field.key, field.label, field.selected);
        out << "</div>";
    }

    void RenderActiveCards(std::ostringstream& out, const ConfigData& config, bool signedIn, SettingsPages::CardLegend& legend, bool editable) {
        struct Group {
            CardTrigger trigger;
            std::string items;
        };
        std::array<Group, kCards.size()> groups;
        size_t count = 0;
        const auto add = [&](CardTrigger trigger, CardId id, bool collapsed = false) {
            const auto end = groups.begin() + count;
            auto group = std::ranges::find(groups.begin(), end, trigger, &Group::trigger);
            if (group == end) {
                group->trigger = std::move(trigger);
                ++count;
            }
            legend.keys[static_cast<size_t>(id)] = static_cast<char>('A' + (group - groups.begin()));
            legend.keyHeld |= group->trigger.held;
            if (!editable) {
                if (!group->items.empty()) group->items += ", ";
                group->items += Escape(CardName(id));
                if (collapsed) group->items += " (collapsed)";
                return;
            }
            const auto dom = WidgetDomId(id);
            group->items += "<div class='row card-member' data-layout-row='" + dom + "'><button class='ghost card-open' data-action='edit-card' data-card='" +
                            dom + "'><span class='grow'>" + Escape(CardName(id)) + (collapsed ? " (collapsed)" : "") +
                            "</span><span class='destination-arrow'>&#x203A;</span></button></div>";
        };
        if (config.second_monitor_mode) {
            using Zone = DashboardLayout::Zone;
            const auto column = [&](Zone zone, const char* label) {
                for (const auto& placement : config.dashboard_layout.widgets) {
                    if (placement.zone == zone && WidgetSettings::Enabled(config, placement.id, true))
                        add({label, {}}, placement.id, placement.collapsed);
                }
            };
            column(Zone::Top, "Top row");
            column(Zone::Left, "Left column");
            column(Zone::Right, "Right column");
            column(Zone::Bottom, "Bottom row");
        } else {
            const auto bindings = SettingsPages::OverlayBindings(config);
            legend.bindings = bindings;
            for (auto id : kCards) {
                if (id == CardId::Tournaments && !signedIn) continue;
                if (!WidgetSettings::Enabled(config, id, false)) continue;
                auto trigger = VisibilitySummary(OverlayLayout::GetWidgetVisibility(config.overlay_layout, id), bindings);
                if (trigger.held && !bindings.empty() && LayoutPresets::PageFor(config, id) == LayoutPresets::OverlayPage::Details)
                    trigger.detail = PageHelp(config, id);
                add(std::move(trigger), id);
            }
        }
        if (count == 0)
            out << "<div class='setting-help'>No active cards. Add a card or choose another preset.</div>";
        for (size_t i = 0; i < count; ++i) {
            const auto& [trigger, items] = groups[i];
            if (!editable) {
                out << "<div class='row legend-row'><div class='layout-key" << (i == 0 ? " first" : "") << "'></div>"
                    << "<div class='legend-trigger setting-name'>" << (trigger.held && !legend.bindings.empty() ? "While held" : Escape(trigger.label)) << "</div>"
                    << "<div class='grow'><div class='setting-help'>" << items << "</div>";
                if (!trigger.detail.empty()) out << "<div class='setting-help legend-detail'>" << Escape(trigger.detail) << "</div>";
                out << "</div></div>";
                continue;
            }
            out << "<div class='card-group'><div class='row gap-sm card-trigger'><div class='layout-key" << (i == 0 ? " first" : "")
                << "'></div><div class='setting-name grow'>" << Escape(trigger.label) << "</div></div>";
            if (!trigger.detail.empty()) out << "<div class='setting-help'>" << Escape(trigger.detail) << "</div>";
            out << items << "</div>";
        }
    }

    void RenderTimingOptions(std::ostringstream& out, const std::string& dom, const Visibility& vis) {
        out << "<div class='row wrap gap-md display-card-options'>";
        if (vis.mode == Visibility::AfterEvent) {
            static const auto seconds = OverlayVisibilitySecondsOptions();
            out << "<div class='row card-rule card-rule-sub'><span class='setting-help'>After</span>"
                << SelectControl("widget_vis_event:" + dom, EventOptions(), OverlayLayout::ToConfigString(vis.event))
                << "<span class='setting-help'>for</span>"
                << SelectControl("widget_vis_seconds:" + dom, seconds, std::to_string(vis.seconds), "seconds-select")
                << "</div>";
        }
        RenderField(out, "widget_vis_key_held:" + dom, "Also while key held", vis.alsoWhileKeyHeld);
        out << "</div>";
    }
}

std::optional<DashboardLayout::WidgetId> SettingsPages::FindCardByName(std::string_view query, bool dashboard) {
    if (query.size() < 3) return std::nullopt;
    std::optional<CardId> match;
    for (auto id : kCards) {
        if (dashboard && id == CardId::Tournaments) continue;
        const auto name = ToLower(CardName(id));
        if (name == query) return id;
        if (name.find(query) == std::string::npos) continue;
        if (match) return std::nullopt;
        match = id;
    }
    return match;
}

SettingsPages::CardLegend SettingsPages::RenderCardLegend(std::ostringstream& out, const ConfigData& config, bool signedIn, bool editable) {
    CardLegend legend;
    RenderActiveCards(out, config, signedIn, legend, editable);
    return legend;
}

std::string SettingsPages::RenderLayoutPreset(const ConfigData& config) {
    std::ostringstream out;
    const bool dashboard = config.second_monitor_mode;
    const auto mode = LayoutPresets::Active(config, dashboard);
    static const auto presets = [] {
        std::vector<SelectOption> options;
        options.reserve(LayoutPresets::kChoices.size());
        for (const auto& choice : LayoutPresets::kChoices)
            options.push_back({choice.key, choice.label});
        return options;
    }();
    out << SelectRow("layout_preset", dashboard ? "Dashboard preset" : "Overlay preset", PresetHelp(mode, dashboard),
                     presets, LayoutPresets::Current(config));
    if (mode == LayoutPresets::Mode::Streamer) {
        out << "<div class='setting-notice'>"
            << (config.streaming_hide_names ? "OBS names stay hidden until you change this in Streaming."
                                            : "OBS sources may show names. Turn on Hide player names in Streaming.")
            << "</div>";
    } else if (config.streaming_enabled && !config.streaming_hide_names) {
        out << "<div class='setting-help section-help'>Streamer hides player names in your OBS sources.</div>";
    }
    return out.str();
}

std::string SettingsPages::RenderCards(const ConfigData& config, bool showDetails, bool signedIn, int width, int height, float dpiScale) {
    std::ostringstream out;
    const bool dashboard = config.second_monitor_mode;
    out << RenderLayoutPreset(config)
        << "<div class='row wrap gap-sm card-options-disclosure'><div class='setting-title grow'>"
        << (!showDetails ? "Active cards" : dashboard ? "Dashboard cards"
                                                      : "Cards and visibility")
        << "</div>";
    if (dashboard && !showDetails) out << Button("fit-dashboard", "Fit on one screen", "ghost compact");
    if (showDetails) out << Button(dashboard ? "dashboard-edit" : "overlay-edit-toggle", "Position cards", "ghost");
    out << Button("toggle-card-details", showDetails ? "Back to layout" : dashboard ? "Manage cards"
                                                                                    : "Cards and visibility")
        << "</div>";
    if (!showDetails) {
        if (dashboard)
            out << "<div class='setting-help'>Fit moves cards between columns and collapses extra stats only if needed. You can undo it.</div>";
        std::ostringstream list;
        const auto legend = RenderCardLegend(list, config, signedIn, true);
        out << "<div id='card-layout' class='card-workspace'><div class='card-list'>" << list.view() << "</div>"
            << RenderLayoutMap(config, legend, width, height, dpiScale, signedIn) << "</div>";
        return out.str();
    }

    out << "<div id='card-details' class='fold-options'>";
    std::array<CardId, kCards.size()> available;
    size_t availableCount = 0;
    bool hasActive = false;
    for (auto widget : kCards) {
        if (widget == CardId::Tournaments && (dashboard || !signedIn)) continue;
        if (!WidgetSettings::Enabled(config, widget, dashboard)) {
            if (!LayoutPresets::HidesWidget(config, widget, dashboard))
                available[availableCount++] = widget;
            continue;
        }
        if (!hasActive && !dashboard) {
            const auto bindings = OverlayBindings(config);
            out << "<div class='setting-help section-help'>"
                << (bindings.empty() ? "Set a Show overlay shortcut in Controls to use While key held."
                                     : "Show overlay shortcut: " + Escape(bindings))
                << "</div><div class='row card-list-head muted'><span class='grow'>Active cards</span>"
                << "<span class='card-head-rule'>Show when</span><span class='card-replay'>Hide in goal replays</span></div>";
        }
        hasActive = true;
        const auto dom = WidgetDomId(widget);
        out << "<div class='display-card-setting' data-layout-row='" << dom << "'><div class='setting-row card-row'>"
            << "<label class='row gap-md grow card-switch'>" << ToggleSwitch("widget_enabled:" + dom, true)
            << "<span class='setting-name'>" << Escape(CardName(widget)) << "</span></label>";
        Visibility vis;
        if (!dashboard) {
            static const auto modes = OverlayVisibilityModeOptions();
            vis = OverlayLayout::GetWidgetVisibility(config.overlay_layout, widget);
            out << "<div class='row card-rule'>"
                << SelectControl("widget_vis_mode:" + dom, modes, OverlayLayout::ToConfigString(vis.mode)) << "</div>";
            if (CanShowDuringReplay(vis)) {
                out << "<label class='row center card-replay' title='Hide during goal replays'>"
                    << ToggleSwitch("widget_vis_hide_replay:" + dom, vis.hideDuringReplay) << "</label>";
            } else {
                out << "<div class='card-replay'></div>";
            }
        }
        out << "</div>";
        if (!dashboard && vis.mode == Visibility::KeyHeld) {
            const auto help = PageHelp(config, widget);
            if (!help.empty()) out << "<div class='setting-help'>" << Escape(help) << "</div>";
        } else if (!dashboard && vis.mode != Visibility::Always) {
            RenderTimingOptions(out, dom, vis);
        }
        out << "</div>";
    }
    if (availableCount) {
        out << "<div class='setting-title card-add-title'>Add cards</div><div class='row wrap'>";
        for (size_t i = 0; i < availableCount; ++i) {
            const auto widget = available[i];
            const auto dom = WidgetDomId(widget);
            out << "<label class='setting-row gap-md card-add' data-layout-row='" << dom << "'><div class='card-add-box'>"
                << "<input type='checkbox' data-setting='widget_enabled:" << dom << "'/>"
                << "<span class='setting-name'>+</span></div><span class='setting-name'>" << Escape(CardName(widget)) << "</span></label>";
        }
        out << "</div>";
    }
    for (auto widget : kCards) {
        const bool needsAccount = widget == CardId::Tournaments && !dashboard && !signedIn;
        if (!needsAccount && !LayoutPresets::HidesWidget(config, widget, dashboard)) continue;
        out << "<div class='row gap-md card-locked'>"
            << ToggleSwitch("widget_enabled:" + WidgetDomId(widget), WidgetSettings::Enabled(config, widget, dashboard), true)
            << "<div class='setting-help'>" << Escape(CardName(widget)) << ". "
            << (needsAccount ? "Sign in under Accounts to see tournaments." : "Hidden in Streamer.") << "</div></div>";
    }
    out << "</div>";
    return out.str();
}

std::string SettingsPages::RenderStatistics(const ConfigData& config, StatGroup group, bool showSessionFields) {
    using Id = DashboardLayout::WidgetId;
    const auto enabled = [&](Id id) { return WidgetSettings::Enabled(config, id, config.second_monitor_mode); };
    std::ostringstream out;
    out << "<div class='row wrap gap-sm stats-groups'>";
    const auto tab = [&](StatGroup id, const char* label) {
        out << "<button class='" << (group == id ? "primary" : "ghost") << "' data-action='stats-group' data-group='"
            << static_cast<int>(id) << "'>" << label << "</button>";
    };
    tab(StatGroup::Session, "Session");
    tab(StatGroup::Roster, "Live roster");
    tab(StatGroup::Ranks, "Lobby ranks");
    tab(StatGroup::Details, "Other cards");
    out << "</div>";

    if (group == StatGroup::Session) {
        out << SectionStart("When Rocket League closes")
            << ToggleControl("reset_session_on_close", "Reset session stats",
                             config.reset_session_on_close ? "" : "Turn this on to get a session recap when you close the game.", config.reset_session_on_close);
        if (config.reset_session_on_close)
            out << ToggleControl("show_session_recap_on_close", "Show a session recap", "", config.show_session_recap_on_close);
        const bool session = enabled(Id::SessionStats);
        const bool dashboard = config.second_monitor_mode;
        std::string visibility;
        if (session && !dashboard) {
            auto trigger = VisibilitySummary(OverlayLayout::GetWidgetVisibility(config.overlay_layout, Id::SessionStats), OverlayBindings(config));
            visibility = std::move(trigger.label);
            if (!trigger.detail.empty()) visibility += " · " + trigger.detail;
        }
        out << SectionEnd()
            << SectionStart("Session Stats card")
            << ToggleControl("widget_enabled:session", dashboard ? "Show on the dashboard" : "Show on the overlay", visibility, session);
        RenderSessionFields(out, config, showSessionFields);
        out << SectionEnd();
        return out.str();
    }
    if (group == StatGroup::Roster) {
        out << SectionStart("Live Match & Roster")
            << ToggleControl("use_rank_icons", "Show rank and playlist icons", "Show rank icons instead of rank names beside each player.", config.use_rank_icons)
            << ToggleControl("show_account_wins_overlay", "Show account wins", "Show each player's total wins beside their match count.", config.show_account_wins_overlay)
            << ToggleControl("show_player_streaks", "Show player streaks", "Show consecutive wins (W3) or losses (L2) in the current playlist when OmniStats ranks are available.", config.show_player_streaks)
            << SectionEnd();
        return out.str();
    }
    if (group == StatGroup::Ranks) {
        out << SectionStart("Lobby Ranks columns");
        if (enabled(Id::LobbyRanks)) {
            out << "<div class='setting-help section-help'>Choose which playlists appear in the table. A dash means no rating is available.</div>"
                << "<div class='row wrap stat-fields'>";
            for (const auto& mode : PlaylistMetadata::kRatingModes) {
                if (!*mode.lobbySetting || (mode.extra && !config.show_extra_playlists)) continue;
                RenderField(out, mode.lobbySetting, mode.label, config.LobbyRankColumn(mode.category));
            }
            out << "</div>";
        } else {
            out << "<div class='setting-help section-help'>"
                << (LayoutPresets::HidesWidget(config, Id::LobbyRanks, config.second_monitor_mode)
                        ? "The Streamer preset hides Lobby Ranks. Choose another preset in Cards &amp; layout to show player ranks."
                        : "Turn on Lobby Ranks in Cards &amp; layout to choose playlists.")
                << "</div>";
        }
        out << SectionEnd();
        return out.str();
    }

    const bool previous = enabled(Id::PreviousGames);
    const bool streaks = enabled(Id::StreaksStats);
    const bool breakdown = enabled(Id::GamemodeBreakdown);
    std::vector<SelectOption> gameCounts;
    for (int count : {10, 20, 30, 40, 50})
        gameCounts.push_back({std::to_string(count), std::to_string(count)});
    out << SectionStart("Card details");
    if (!previous || !streaks || !breakdown)
        out << "<div class='setting-help section-help'>Turn on a card in Cards &amp; layout to change its options here.</div>";
    out << SelectRow("previous_games_limit", "Previous games to show", "The dashboard shows more when there is room.", gameCounts, std::to_string(config.previous_games_limit), !previous)
        << ToggleControl("show_longest_loss_streak", "Show longest loss streak", "", config.show_longest_loss_streak, !streaks)
        << ToggleControl("show_gamemode_record_1v1", "1v1 breakdown", "", config.show_gamemode_record_1v1, !breakdown)
        << ToggleControl("show_gamemode_record_2v2", "2v2 breakdown", "", config.show_gamemode_record_2v2, !breakdown)
        << ToggleControl("show_gamemode_record_3v3", "3v3 breakdown", "", config.show_gamemode_record_3v3, !breakdown)
        << SelectRow("gamemode_breakdown_scope", "Gamemode breakdown scope", "", GamemodeScopeOptions(), GamemodeScopeValue(config), !breakdown)
        << SectionEnd();
    return out.str();
}

std::string SettingsPages::RenderReminders(const ConfigData& config, bool signedIn, const Tournaments::ScheduleSnapshot& tournaments) {
    std::ostringstream out;
    out << SectionStart("Tournament reminders")
        << "<div class='setting-help section-help'>Reminders work even when the tournament countdown card is off.</div>";
    if (!signedIn) out << "<div class='setting-notice'>Sign in under Accounts to get the tournament schedule.</div>";
    const bool disabled = !signedIn;
    std::string regionHelp = "Not detected yet. Open Rocket League to detect your region.";
    if (tournaments.regionSource == "ping")
        regionHelp = "Auto uses your lowest-ping server (" + tournaments.detectedServer + ", " + std::to_string(tournaments.detectedPingMs) + " ms).";
    else if (tournaments.regionSource == "matches")
        regionHelp = "Auto uses your recent matchmaking region.";
    const std::string autoLabel = tournaments.group.empty() ? "Auto" : "Auto (" + tournaments.group + ")";
    out << SelectRow("tournament_region", "Region", regionHelp,
                     {{"auto", autoLabel}, {"US", "US"}, {"EU", "Europe"}, {"OCE", "Oceania"}, {"SAM", "South America"}, {"ASIA", "Asia"}, {"ME", "Middle East"}, {"SAF", "South Africa"}},
                     config.tournament_region, disabled)
        << SelectRow("tournament_reminder_minutes", "Remind me", "A short notice appears on screen, even during matches.",
                     {{"0", "Off"}, {"5", "5 min before"}, {"10", "10 min before"}, {"15", "15 min before"}}, std::to_string(config.tournament_reminder_minutes), disabled)
        << ToggleControl("tournament_reminder_standard_only", "Standard tournaments only", "Only 2v2 and 3v3 Soccar.", config.tournament_reminder_standard_only, disabled);
    if (config.second_monitor_mode)
        out << ToggleControl("tournament_sound_cue", "Sound cue", "Play a sound when a tournament is about to start.", config.tournament_sound_cue, disabled);
    out << SectionEnd();
    return out.str();
}
