#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include "ui/rml/settings/SettingsPages.hpp"
#include <commdlg.h>

#include "core/config/AppVersion.hpp"
#include "utils/Storage.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "database/DatabaseManager.hpp"
#include "ui/UiState.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include <memory>
#include <mutex>
#include <string>
#include "ui/Formatting.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/backend/RmlInputWin32.hpp"
#include "ui/rml/widgets/RmlMmrGraphLines.hpp"

#include "ui/rml/controller/RmlUiHelpers.hpp"

using namespace RmlUiDetail;

std::string SettingsPages::RenderTroubleshooting(const ConfigData& config, const std::shared_ptr<UiState>& state, const std::string& statsApiPathError) {
    StatsApiConfig::CheckResult result;
    if (state) {
        std::lock_guard lock(state->status->statsApiMutex);
        result = state->status->statsApiResult;
    }
    using Connection = StatsApiConfig::Connection;
    const auto connection = state ? state->status->statsApiConnection.load(std::memory_order_relaxed) : Connection::Disconnected;
    const char* live = connection == Connection::Receiving        ? "Receiving Rocket League data."
                       : connection == Connection::WaitingForData ? "Connected. Waiting for the first game event."
                                                                  : "Disconnected. Start Rocket League or check the configuration below.";
    std::ostringstream out;
    out << SectionStart("Rocket League connection")
        << "<div class='setting-help section-help'>OmniStats reads live stats through Rocket League's local Stats API.</div>"
        << SelectRow("stats_api_startup_behavior", "Stats API startup behavior", "Windows may ask for permission to fix the config.",
                     {{"ask", "Ask before fixing"}, {"auto_fix", "Automatically fix"}, {"never", "Never ask or fix"}}, config.stats_api_startup_behavior)
        << "<div class='setting-row'><div class='setting-info'><div class='setting-name'>Detected path</div><div class='setting-help mono'>" << Escape(result.path.empty() ? "(none)" : result.path) << "</div></div></div>"
        << "<div class='setting-row'><div class='setting-info'><div class='setting-name'>Live data</div><div class='setting-help'>" << live << "</div></div></div>"
        << ActionRow("Configuration", StatsApiConfig::GetStatusMessage(result.status),
                     Button("statsapi-check", "Check again", "ghost") +
                         (result.CanRepair() ? Button("statsapi-fix", "Fix config", "primary") : std::string{}));
    if (!result.message.empty() && result.status != StatsApiConfig::Status::Valid) out << "<div class='setting-help loss'>" << Escape(result.message) << "</div>";
    if (result.rlRunning && (result.status != StatsApiConfig::Status::Valid || connection != Connection::Receiving)) {
        out << "<div class='setting-notice'>If you changed the configuration while Rocket League was open, restart the game.</div>";
    }
    out << "<div class='setting-row'><div class='setting-info'><div class='setting-name'>Manual config path</div><div class='setting-help'>TAStatsAPI.ini, or DefaultStatsAPI.ini when TAStatsAPI.ini does not exist.</div></div><div class='row gap-sm'><input class='text' style='width:300dp' data-setting='statsapi_path' value='" << Escape(config.rocket_league_stats_api_config_path) << "'/>" << Button("statsapi-browse", "Browse...", "ghost") << "</div></div>";
    if (!statsApiPathError.empty()) out << "<div class='setting-help loss'>" << Escape(statsApiPathError) << "</div>";
    out << SectionEnd();
    out << SectionStart("Diagnostics and logs")
        << ToggleControl("debug_logging", "Verbose debug logging", "Off by default. Sensitive identifiers are redacted when disabled.", config.debug_logging)
        << ActionRow("Diagnostics summary", "Start with this short summary when asking for help.", Button("copy-diagnostics-summary", "Copy", "ghost"))
        << ActionRow("Support bundle", "Review the ZIP before sharing it privately with support. Logs may contain personal details.", Button("create-support-bundle", "Create", "primary"))
        << ActionRow("Log file", "", Button("show-log", "Show", "ghost"))
        << SectionEnd();
    return out.str();
}
