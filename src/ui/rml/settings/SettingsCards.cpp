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
            return "Each preset keeps your edits. Return to Custom for your own layout.";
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

    std::string VisibilitySummary(const Visibility& vis, const std::string& bindings) {
        std::string label;
        switch (vis.mode) {
        case Visibility::Always:
            label = "Always";
            break;
        case Visibility::KeyHeld:
            label = bindings.empty() ? "Set a Show overlay shortcut in Controls" : "Hold " + bindings;
            break;
        case Visibility::AlwaysInMatch:
            label = "In matches";
            break;
        case Visibility::MenusOnly:
            label = "In menus";
            break;
        case Visibility::AfterEvent: {
            const auto event = std::ranges::find(EventOptions(), OverlayLayout::ToConfigString(vis.event), &SelectOption::value);
            label = event->label + " for " + std::to_string(vis.seconds) + " s";
            break;
        }
        }
        if (vis.mode != Visibility::KeyHeld && vis.mode != Visibility::Always && vis.alsoWhileKeyHeld && !bindings.empty())
            label += " · Also while holding " + bindings;
        if (vis.hideDuringReplay && CanShowDuringReplay(vis)) label += " · Hidden during goal replays";
        return label;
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
        out << "<div class='row wrap stat-fields'>";
        for (const auto& field : fields)
            RenderField(out, field.key, field.label, field.selected);
        out << "</div>";
    }

    void RenderActiveCards(std::ostringstream& out, const ConfigData& config, bool signedIn) {
        struct Group {
            std::string label;
            std::string cards;
        };
        std::array<Group, kCards.size()> groups;
        size_t count = 0;
        const auto add = [&](std::string label, CardId id, bool collapsed = false) {
            auto end = groups.begin() + count;
            auto group = std::find_if(groups.begin(), end, [&](const Group& g) { return g.label == label; });
            if (group == end) {
                group->label = std::move(label);
                ++count;
            } else {
                group->cards += " · ";
            }
            group->cards += CardName(id);
            if (collapsed) group->cards += " (collapsed)";
        };
        if (config.second_monitor_mode) {
            using Zone = DashboardLayout::Zone;
            const auto column = [&](Zone zone, const char* label) {
                for (const auto& placement : config.dashboard_layout.widgets) {
                    if (placement.zone == zone && WidgetSettings::Enabled(config, placement.id, true))
                        add(label, placement.id, placement.collapsed);
                }
            };
            column(Zone::Top, "Top row");
            column(Zone::Left, "Left column");
            column(Zone::Right, "Right column");
            column(Zone::Bottom, "Bottom row");
        } else {
            const auto bindings = SettingsPages::OverlayBindings(config);
            for (auto id : kCards) {
                if (id == CardId::Tournaments && !signedIn) continue;
                if (WidgetSettings::Enabled(config, id, false))
                    add(VisibilitySummary(OverlayLayout::GetWidgetVisibility(config.overlay_layout, id), bindings), id);
            }
        }
        if (count == 0)
            out << "<div class='setting-help'>No active cards. Add a card or choose another preset.</div>";
        for (size_t i = 0; i < count; ++i) {
            out << "<div class='setting-row'><div class='setting-info'><div class='setting-name'>"
                << Escape(groups[i].label) << "</div><div class='setting-help'>" << Escape(groups[i].cards) << "</div></div></div>";
        }
    }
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

std::string SettingsPages::RenderCards(const ConfigData& config, bool showDetails, bool signedIn) {
    std::ostringstream out;
    const bool dashboard = config.second_monitor_mode;
    out << RenderLayoutPreset(config)
        << "<div class='settings-disclosure card-options-disclosure gap-sm'>"
        << Button(dashboard ? "dashboard-edit" : "overlay-edit-toggle", "Position cards", "ghost")
        << Button("toggle-card-details", showDetails ? "Back to overview" : "Add or edit cards", "ghost")
        << "</div>";
    if (!showDetails) {
        out << SectionStart("Active cards");
        RenderActiveCards(out, config, signedIn);
        out << SectionEnd();
        return out.str();
    }
    out << SectionStart(dashboard ? "Dashboard cards" : "Cards and visibility");
    if (!dashboard) {
        const auto bindings = OverlayBindings(config);
        out << "<div class='setting-help section-help'>"
            << (bindings.empty() ? "Set a Show overlay shortcut in Controls to use While key held."
                                 : "Show overlay shortcut: " + Escape(bindings))
            << "</div><div class='row card-list-head muted'><span class='grow'>Card</span>"
            << "<span class='card-head-rule'>Show when</span><span class='card-replay'>Hide in goal replays</span>"
            << "<span class='card-head-toggle'>On</span></div>";
    }
    for (auto widget : kCards) {
        const bool tournament = widget == CardId::Tournaments;
        if (dashboard && tournament) continue;
        const bool enabled = WidgetSettings::Enabled(config, widget, dashboard);
        const bool disabled = (tournament && !signedIn) || LayoutPresets::HidesWidget(config, widget, dashboard);
        const std::string dom = WidgetDomId(widget);
        out << "<div class='display-card-setting'><div class='setting-row card-row'><div class='setting-info'><div class='setting-name'>"
            << Escape(CardName(widget)) << "</div>";
        if (disabled) out << "<div class='setting-help'>" << (tournament ? "Sign in under Accounts to see tournaments." : "Hidden in Streamer.") << "</div>";
        out << "</div>";
        const bool showRules = enabled && !disabled && !dashboard;
        Visibility vis;
        if (showRules) {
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
        out << ToggleSwitch("widget_enabled:" + dom, enabled, disabled) << "</div>";
        if (showRules && vis.mode != Visibility::KeyHeld && vis.mode != Visibility::Always) {
            out << "<div class='row wrap gap-lg display-card-options'>";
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
        out << "</div>";
    }
    out << SectionEnd();
    return out.str();
}

std::string SettingsPages::RenderStatistics(const ConfigData& config, StatGroup group, bool showSessionFields) {
    using Id = DashboardLayout::WidgetId;
    const auto enabled = [&](Id id) { return WidgetSettings::Enabled(config, id, config.second_monitor_mode); };
    std::ostringstream out;
    out << "<div class='row gap-sm stats-groups'>";
    const auto tab = [&](StatGroup id, const char* label) {
        out << "<button class='" << (group == id ? "primary" : "ghost") << "' data-action='stats-group' data-group='"
            << static_cast<int>(id) << "'>" << label << "</button>";
    };
    tab(StatGroup::Session, "Session");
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
        if (session && !dashboard)
            visibility = VisibilitySummary(OverlayLayout::GetWidgetVisibility(config.overlay_layout, Id::SessionStats), OverlayBindings(config));
        out << SectionEnd()
            << SectionStart("Session Stats card")
            << ToggleControl("widget_enabled:session", dashboard ? "Show on the dashboard" : "Show on the overlay", visibility, session);
        RenderSessionFields(out, config, showSessionFields);
        out << SectionEnd();
        return out.str();
    }
    if (group == StatGroup::Ranks) {
        const bool lobby = enabled(Id::LobbyRanks);
        out << SectionStart("Rank labels")
            << ToggleControl("use_rank_icons", "Use rank & playlist icons", "", config.use_rank_icons)
            << ToggleControl("show_account_wins_overlay", "Account wins", "", config.show_account_wins_overlay)
            << SectionEnd()
            << SectionStart("Lobby rank playlists");
        if (lobby) {
            out << "<div class='row wrap stat-fields'>";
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
    out << SelectRow("previous_games_limit", "Previous games to show", "", gameCounts, std::to_string(config.previous_games_limit), !previous)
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
