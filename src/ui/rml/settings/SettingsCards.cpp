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

std::string SettingsPages::RenderCards(const ConfigData& config, bool showDetails, bool signedIn) {
    std::ostringstream out;
    const bool dashboard = config.second_monitor_mode;
    static const auto presets = [] {
        std::vector<SelectOption> options;
        options.reserve(LayoutPresets::kChoices.size());
        for (const auto& choice : LayoutPresets::kChoices)
            options.push_back({choice.key, choice.label});
        return options;
    }();
    out << SectionStart(dashboard ? "Dashboard cards" : "Overlay cards")
        << SelectRow("layout_preset", "Layout preset", "Each preset keeps your edits. Choose Custom to restore your original cards.",
                     presets, LayoutPresets::Current(config));
    if (LayoutPresets::Active(config, dashboard) == LayoutPresets::Mode::Streamer) {
        out << "<div class='setting-notice'>Streamer hides roster and lobby cards. "
            << (config.streaming_hide_names ? "OBS names stay hidden until you change this in Streaming."
                                            : "OBS sources may show names. Turn on Hide player names in Streaming.")
            << "</div>";
    } else if (!config.streaming_hide_names) {
        out << "<div class='setting-help section-help'>Choosing Streamer also hides player names in OBS. It won't start a server.</div>";
    }
    out << ActionRow("Card positions", dashboard ? "Move and resize cards on the dashboard." : "Move, resize, and dock cards on screen.",
                     Button(dashboard ? "dashboard-edit" : "overlay-edit-toggle", "Position cards", "ghost"));
    std::vector<DashboardLayout::WidgetId> cards = {
        DashboardLayout::WidgetId::LiveRoster,
        DashboardLayout::WidgetId::LiveMatchStats, DashboardLayout::WidgetId::SessionStats,
        DashboardLayout::WidgetId::RankProgress, DashboardLayout::WidgetId::MmrGraph,
        DashboardLayout::WidgetId::PreviousGames, DashboardLayout::WidgetId::LobbyRanks,
        DashboardLayout::WidgetId::DemoTracker, DashboardLayout::WidgetId::StreaksStats,
        DashboardLayout::WidgetId::GamemodeBreakdown};
    if (!dashboard) cards.insert(cards.begin(), DashboardLayout::WidgetId::Tournaments);
    out << "<div class='settings-disclosure card-options-disclosure'>"
        << Button("toggle-card-details", showDetails ? "Hide advanced visibility" : "Advanced visibility", "ghost")
        << "</div>";
    out << "<div class='row card-list-head'><span class='grow'>Card</span>";
    if (!dashboard) out << "<span class='card-head-rule'>Show when</span>";
    out << "<span class='card-head-toggle'>On</span></div>";
    for (auto widget : cards) {
        const bool tournament = widget == DashboardLayout::WidgetId::Tournaments;
        const bool enabled = WidgetSettings::Enabled(config, widget, dashboard);
        const bool disabled = (tournament && !signedIn) || LayoutPresets::HidesWidget(config, widget, dashboard);
        const std::string dom = WidgetDomId(widget);
        out << "<div class='display-card-setting'><div class='setting-row card-row'><div class='setting-info'><div class='setting-name'>"
            << Escape(tournament ? "Tournament countdown" : DashboardLayout::GetWidgetDisplayName(widget)) << "</div>";
        if (disabled) out << "<div class='setting-help'>" << (tournament ? "Sign in under Accounts to see tournaments." : "Hidden in Streamer.") << "</div>";
        out << "</div>";
        const bool showRules = enabled && !disabled && !dashboard;
        const auto vis = OverlayLayout::GetWidgetVisibility(config.overlay_layout, widget);
        if (showRules) {
            out << "<div class='row card-rule'>"
                << SelectControl("widget_vis_mode:" + dom, OverlayVisibilityModeOptions(), OverlayLayout::ToConfigString(vis.mode)) << "</div>";
        }
        out << ToggleSwitch("widget_enabled:" + dom, enabled, disabled) << "</div>";
        if (showRules && vis.mode == OverlayLayout::Visibility::AfterEvent) {
            out << "<div class='row card-rule card-rule-sub'><span class='card-rule-label'>After</span>"
                << SelectControl("widget_vis_event:" + dom, OverlayVisibilityEventOptions(), OverlayLayout::ToConfigString(vis.event))
                << "<span class='card-rule-label'>for</span>"
                << SelectControl("widget_vis_seconds:" + dom, OverlayVisibilitySecondsOptions(), std::to_string(vis.seconds), "seconds-select")
                << "</div>";
        }
        if (showRules && showDetails) {
            const bool keyHeldOption = vis.mode == OverlayLayout::Visibility::AlwaysInMatch ||
                                       vis.mode == OverlayLayout::Visibility::MenusOnly ||
                                       vis.mode == OverlayLayout::Visibility::AfterEvent;
            out << "<div class='display-card-options'>";
            if (keyHeldOption)
                out << ToggleControl("widget_vis_key_held:" + dom, "Also show while key held", "", vis.alsoWhileKeyHeld);
            out << ToggleControl("widget_vis_hide_replay:" + dom, "Hide during goal replays", "", vis.hideDuringReplay)
                << "</div>";
        }
        out << "</div>";
    }
    out << SectionEnd();
    return out.str();
}

std::string SettingsPages::RenderStatistics(const ConfigData& config, StatGroup group) {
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
        out << SectionStart("Sessions")
            << ToggleControl("reset_session_on_close", "Reset session when Rocket League closes", "Start a fresh session record each time you close the game.", config.reset_session_on_close)
            << ToggleControl("show_session_recap_on_close", "Show a session recap afterwards", "Requires resetting the session when Rocket League closes.", config.show_session_recap_on_close, !config.reset_session_on_close)
            << SectionEnd()
            << SectionStart("Session card")
            << ToggleControl("show_session_record", "Record", "", config.show_session_record)
            << ToggleControl("show_session_goals", "Goals", "", config.show_session_goals)
            << ToggleControl("show_session_saves", "Saves", "", config.show_session_saves)
            << ToggleControl("show_session_demos", "Demos", "", config.show_session_demos)
            << ToggleControl("show_session_boost", "Boost", "", config.show_session_boost)
            << ToggleControl("show_session_assists", "Assists", "", config.show_session_assists)
            << ToggleControl("show_session_goal_participation", "Goal participation", "", config.show_session_goal_participation)
            << ToggleControl("show_session_mmr_change", "MMR change", "", config.show_session_mmr_change)
            << SectionEnd();
        return out.str();
    }
    if (group == StatGroup::Ranks) {
        const bool lobby = enabled(Id::LobbyRanks);
        out << SectionStart("Rank labels")
            << ToggleControl("use_rank_icons", "Use rank & playlist icons", "", config.use_rank_icons)
            << ToggleControl("show_account_wins_overlay", "Account wins", "", config.show_account_wins_overlay)
            << SectionEnd()
            << SectionStart("Lobby rank playlists");
        if (!lobby) out << "<div class='setting-help section-help'>Turn on Lobby ranks in Cards &amp; layout to choose playlists.</div>";
        for (const auto& mode : PlaylistMetadata::kRatingModes) {
            if (!*mode.lobbySetting || (mode.extra && !config.show_extra_playlists)) continue;
            out << ToggleControl(mode.lobbySetting, mode.label, "", config.LobbyRankColumn(mode.category), !lobby);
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
