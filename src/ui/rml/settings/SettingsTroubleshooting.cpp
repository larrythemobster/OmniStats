#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include "ui/rml/settings/SettingsPages.hpp"
#include "core/config/AppVersion.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "ui/UiState.hpp"
#include "ui/WhatsNew.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "utils/SupportBundle.hpp"

#include <ctime>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>

using namespace RmlUiDetail;

std::string SettingsPages::RenderTroubleshooting(const ConfigData& config, const std::shared_ptr<UiState>& state, const std::string& statsApiPathError, bool showPath) {
    StatsApiConfig::CheckResult result;
    bool checked = false;
    if (state) {
        std::lock_guard lock(state->status->statsApiMutex);
        result = state->status->statsApiResult;
        checked = state->status->statsApiChecked.load();
    }
    using Connection = StatsApiConfig::Connection;
    const auto connection = state ? state->status->statsApiConnection.load(std::memory_order_relaxed) : Connection::Disconnected;
    const auto advice = DescribeStatsApi(result, checked, connection);
    const bool repairing = result.repair == StatsApiConfig::RepairState::InProgress;
    const bool canFix = checked && result.CanRepair();
    const bool needsFile = checked && result.status != StatsApiConfig::Status::Valid && !canFix;
    std::string actions;
    if (canFix)
        actions = Button("statsapi-fix", result.repair == StatsApiConfig::RepairState::Failed ? "Try again" : "Set up live stats", "primary", repairing);
    actions += Button("statsapi-check", checked ? "Check again" : "Check connection", !checked || (needsFile && !result.rlRunning) ? "primary" : "ghost", repairing);

    const auto& savedPath = config.rocket_league_stats_api_config_path;
    std::ostringstream out;
    out << SectionStart("Rocket League connection");
    const std::time_t lastEvent = state ? state->status->statsApiLastEventUnix.load(std::memory_order_relaxed) : 0;
    std::tm utc{};
    if (lastEvent > 0 && gmtime_s(&utc, &lastEvent) == 0) {
        char stamp[32]{};
        std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M UTC", &utc);
        out << "<div class='setting-help'>Last game event: " << stamp << "</div>";
    } else {
        out << "<div class='setting-help'>No game events received since startup.</div>";
    }
    const auto selected = OnboardingView::InstallationLabel(result.path, result.launcher);
    if (!selected.empty())
        out << "<div class='setting-name' style='margin-top:8dp'>Selected: " << Escape(selected) << "</div>";
    out << OnboardingView::InstallationChoices(result, showPath)
        << "<div class='row wrap gap-sm' style='margin:8dp 0'>"
        << Button("statsapi-browse", selected.empty() ? "Choose file..." : "Change installation", needsFile && result.rlRunning ? "primary" : "ghost", repairing)
        << Button("settings-group:statsapi", showPath ? "Hide path" : "Show full path", "ghost") << "</div>";
    if (showPath) {
        out << "<div id='options-statsapi'>";
        if (!result.path.empty()) out << "<div class='label mono status-path'>" << Escape(result.path) << "</div>";
        out << ActionRow("Custom Stats API file", "Paste a path or leave blank to find the game automatically.",
                         "<input class='text' style='width:190dp' data-setting='statsapi_path' value='" + Escape(savedPath) + "'" +
                             (repairing ? " disabled='disabled'" : "") + "/>")
            << "</div>";
    }
    if (needsFile && result.installations.empty())
        out << "<div class='setting-help'>In TAGame\\Config, choose TAStatsAPI.ini if present. Otherwise choose DefaultStatsAPI.ini.</div>";
    out << ActionRow(advice.title, advice.help, actions);
    if (!statsApiPathError.empty())
        out << "<div class='setting-notice'>Path not saved. " << Escape(statsApiPathError) << "</div>";
    else if (canFix && result.repair == StatsApiConfig::RepairState::Failed)
        out << "<div class='setting-notice'>To fix the file manually, set PacketSendRate=30 and Port=" << result.expectedPort
            << " under [TAGame.MatchStatsExporter_TA].</div>";
    out << SelectRow("stats_api_startup_behavior", "Fix Stats API issues at startup", "Windows may ask for permission to edit the file.",
                     {{"ask", "Ask before fixing"}, {"auto_fix", "Automatically fix"}, {"never", "Never ask or fix"}}, config.stats_api_startup_behavior)
        << SectionEnd();
    out << SectionStart("Diagnostics and logs")
        << ActionRow("Diagnostics summary", "Start here for support. Copies app and Windows versions, connection checks and database counts.",
                     Button("copy-diagnostics-summary", "Copy summary", "ghost"))
        << ActionRow("Support bundle", SupportBundle::ContentsPreview,
                     Button("create-support-bundle", "Save ZIP", "ghost", repairing))
        << (WhatsNew::Current().empty() ? std::string{} : ActionRow("What's new", std::string("Changes in version ") + AppVersion::Current + ".", Button("whats-new-open", "Show changes", "ghost")))
        << ActionRow("Log file", "Check for personal details before sharing.", Button("show-log", "Show in folder", "ghost"))
        << ToggleControl("debug_logging", "Verbose debug logging", "Leave off to hide sensitive IDs in new logs. Turn on only while troubleshooting.", config.debug_logging)
        << SectionEnd();
    return out.str();
}
