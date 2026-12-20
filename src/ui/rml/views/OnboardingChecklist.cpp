#include "ui/rml/views/OnboardingView.hpp"

#include "ui/UiStatus.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"

#include <mutex>
#include <sstream>

using namespace RmlUiDetail;

std::string OnboardingView::RenderChecklist(const ConfigData& config, const UiStatus& status, int cardsPage, int troubleshootingPage) const {
    if (m_showFirstMatchSaved)
        return ActionRow("First match saved", "Your result is in History on this PC.", Button("history-open", "View history", "ghost"));
    if (!config.onboarding_checklist_pending || !config.onboarding_completed) return {};

    using Connection = StatsApiConfig::Connection;
    const auto connection = status.statsApiConnection.load(std::memory_order_relaxed);
    const bool receiving = connection == Connection::Receiving;
    const bool verified = receiving || config.onboarding_connection_verified;
    const bool checked = status.statsApiChecked.load();
    bool configured, running, repairable;
    {
        std::lock_guard lock(status.statsApiMutex);
        configured = checked && status.statsApiResult.status == StatsApiConfig::Status::Valid;
        running = status.statsApiResult.rlRunning;
        repairable = status.statsApiResult.CanRepair();
    }

    std::ostringstream out;
    out << "<div class='setting-section first-match-checklist'><div class='row'>"
        << "<div class='setting-title grow'>Your first match</div><div class='label'>"
        << config.onboarding_completed + configured + config.onboarding_layout_chosen + verified << " of 5 complete</div></div>";
    bool next = true;
    const auto step = [&](bool done, const char* title, const char* help = "", int page = -1, const char* action = "") {
        out << "<div class='setting-row'>";
        if (done)
            out << "<div class='step-state win'>Done</div>";
        else if (next)
            out << "<div class='step-state value'>Next</div>";
        else
            out << "<div class='step-state muted'>To do</div>";
        out << "<div class='setting-info'><div class='setting-name'>" << title << "</div>";
        if (*help) out << "<div class='setting-help'>" << help << "</div>";
        out << "</div>";
        if (page >= 0)
            out << "<button class='ghost' data-action='settings-page' data-page='" << page << "'>" << action << "</button>";
        out << "</div>";
        if (!done) next = false;
    };

    step(config.onboarding_completed, "OmniStats installed");
    if (configured) {
        step(true, "Rocket League configured");
    } else {
        const char* help = !checked     ? "Check the Stats API configuration in Troubleshooting."
                           : repairable ? "Fix the Stats API config, then restart Rocket League."
                                        : "Find the Stats API file in Troubleshooting and check it again.";
        step(false, "Set up Rocket League", help, troubleshootingPage, "Troubleshooting");
    }
    if (config.onboarding_layout_chosen)
        step(true, config.second_monitor_mode ? "Second-monitor dashboard" : "In-game overlay");
    else
        step(false, "Pick a layout", "Choose a preset in Cards or change the display mode below.", cardsPage, "Choose layout");

    const char* live = receiving                                  ? "Receiving Rocket League data."
                       : connection == Connection::WaitingForData ? "Connected. Join a match to send the first game event."
                       : !configured                              ? "Disconnected."
                       : running                                  ? "Disconnected. If you changed the config, restart Rocket League."
                                                                  : "Start Rocket League and join a match.";
    const char* title = receiving  ? "Game data verified"
                        : verified ? "Game data verified earlier"
                                   : "Verify the connection";
    step(verified, title, live, configured && !receiving ? troubleshootingPage : -1, "Troubleshooting");
    step(false, "Finish a match", "OmniStats saves your result in History on this PC. No sign-in needed.");
    out << "</div>";
    return out.str();
}
