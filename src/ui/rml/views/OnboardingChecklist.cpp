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
    bool checked, running, repairable;
    StatsApiConfig::Status apiStatus;
    {
        std::lock_guard lock(status.statsApiMutex);
        checked = status.statsApiChecked.load();
        apiStatus = status.statsApiResult.status;
        running = status.statsApiResult.rlRunning;
        repairable = status.statsApiResult.CanRepair();
    }
    const bool configured = checked && apiStatus == StatsApiConfig::Status::Valid;

    std::ostringstream out;
    out << "<div class='setting-section first-match-checklist'><div class='row'>"
        << "<div class='setting-title grow'>Your first match</div><div class='label'>"
        << config.onboarding_completed + configured + config.onboarding_layout_chosen + verified << " of 5 complete</div></div>";
    const auto next = [&](const char* title, const char* help, int page, const char* action = "Troubleshooting") {
        out << "<div class='setting-row'><div class='setting-info'><div class='setting-name'>" << title
            << "</div><div class='setting-help'>" << help << "</div></div>";
        if (page >= 0)
            out << "<button class='ghost' data-action='settings-page' data-page='" << page << "'>" << action << "</button>";
        out << "</div>";
    };

    if (!configured) {
        const char* help = "Check the Stats API config so OmniStats can read live match data.";
        if (checked) {
            if (repairable)
                help = "Fix the Stats API config, then restart Rocket League.";
            else if (apiStatus == StatsApiConfig::Status::NotFound)
                help = "Choose the Stats API file and check it again.";
            else
                help = "Check access to the Stats API file and try again.";
        }
        next("Set up Rocket League", help, troubleshootingPage);
    } else if (running && connection == Connection::Disconnected) {
        next("Reconnect Rocket League", "Disconnected. If you changed the config, restart Rocket League.", troubleshootingPage);
    } else if (!config.onboarding_layout_chosen) {
        next("Pick a layout", "Choose a card preset or change the display mode below.", cardsPage, "Choose layout");
    } else if (receiving) {
        next("Finish a match", "Receiving Rocket League data. OmniStats saves your result in History on this PC. No sign-in needed.", -1);
    } else if (connection == Connection::WaitingForData) {
        next("Join a match", "Connected. Waiting for the first game event.", troubleshootingPage);
    } else {
        next("Start Rocket League", verified ? "Game data verified earlier. Finish a match to save your result in History." : "Join a match to check the live connection.", troubleshootingPage);
    }
    out << "</div>";
    return out.str();
}
