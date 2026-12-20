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
    bool checked;
    StatsApiConfig::CheckResult result;
    {
        std::lock_guard lock(status.statsApiMutex);
        checked = status.statsApiChecked.load();
        result = status.statsApiResult;
    }
    const bool configured = checked && result.status == StatsApiConfig::Status::Valid;

    std::ostringstream out;
    out << "<div class='setting-section first-match-checklist'><div class='row'>"
        << "<div class='setting-title grow'>Your first match</div><div class='label'>"
        << config.onboarding_completed + configured + config.onboarding_layout_chosen + verified << " of 5 complete</div></div>";
    const auto pageButton = [](int page, const char* label) {
        return "<button class='ghost' data-action='settings-page' data-page='" + std::to_string(page) + "'>" + label + "</button>";
    };

    const auto step = [&](std::string_view title, std::string_view help, std::string_view actions = {}) {
        out << "<div class='setting-name'>" << Escape(title) << "</div>"
            << "<div class='label first-match-instruction'>" << Escape(help) << "</div>";
        if (!actions.empty()) out << "<div class='row wrap gap-sm first-match-actions'>" << actions << "</div>";
    };

    if (!configured || (result.rlRunning && connection == Connection::Disconnected)) {
        const auto advice = DescribeStatsApi(result, checked, connection);
        std::string actions;
        if (result.repair != StatsApiConfig::RepairState::InProgress) {
            if (!checked)
                actions = Button("statsapi-check", "Check connection", "primary");
            else if (result.CanRepair())
                actions = Button("statsapi-fix", result.repair == StatsApiConfig::RepairState::Failed ? "Try again" : "Set up live stats", "primary");
            else if (result.status == StatsApiConfig::Status::NotFound)
                actions = Button("statsapi-check", "Check again", "primary") + Button("statsapi-browse", "Choose file...", "ghost");
            if (checked) actions += pageButton(troubleshootingPage, "Troubleshooting");
        }
        step(advice.title, advice.help, actions);
    } else if (!config.onboarding_layout_chosen) {
        step("Pick a layout", "Choose a card preset or change the display mode below.", pageButton(cardsPage, "Choose layout"));
    } else if (receiving) {
        step("Finish a match", "Receiving Rocket League data. OmniStats saves your result in History on this PC. No sign-in needed.");
    } else if (connection == Connection::WaitingForData) {
        step("Join a match", "Connected. Waiting for the first game event.");
    } else {
        step("Start Rocket League", verified ? "Game data verified earlier. Finish a match to save your result in History." : "Join a match to check the live connection.");
    }
    out << "</div>";
    return out.str();
}
