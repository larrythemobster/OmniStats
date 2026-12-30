#include "ui/rml/views/OnboardingView.hpp"

#include "ui/UiStatus.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"

#include <mutex>
#include <sstream>

using namespace RmlUiDetail;

std::string OnboardingView::RenderChecklist(const ConfigData& config, const UiStatus& status, int cardsPage, int troubleshootingPage) const {
    if (m_showFirstMatchSaved || !config.onboarding_checklist_pending || !config.onboarding_completed) return {};

    using Connection = StatsApiConfig::Connection;
    const auto connection = status.statsApiConnection.load(std::memory_order_relaxed);
    const bool receiving = connection == Connection::Receiving;
    const bool verified = receiving || status.statsApiLastEventUnix.load(std::memory_order_relaxed) > 0 || config.onboarding_connection_verified;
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
    if (config.onboarding_skipped)
        out << "<div class='setting-help'>Setup skipped. " << Escape(SettingsHint(config)) << "</div>";
    const auto pageButton = [](int page, const char* label) {
        return "<button class='ghost' data-action='settings-page' data-page='" + std::to_string(page) + "'>" + label + "</button>";
    };

    const auto step = [&](std::string_view title, std::string_view help, std::string_view actions = {}) {
        out << "<div class='setting-name'>" << Escape(title) << "</div>"
            << "<div class='label first-match-instruction'>" << Escape(help) << "</div>";
        if (!actions.empty()) out << "<div class='row wrap gap-sm first-match-actions'>" << actions << "</div>";
    };

    if (receiving) {
        step("Finish this match", "OmniStats will save the result in History on this PC. No sign-in needed.");
    } else if (connection == Connection::WaitingForData) {
        step("Join a match", "Connected. Waiting for the first game event.");
    } else if (!configured || result.rlRunning || DifferentInstallationRunning(result)) {
        const auto advice = DescribeStatsApi(result, checked, connection);
        std::string actions;
        if (result.repair != StatsApiConfig::RepairState::InProgress) {
            if (!checked)
                actions = Button("statsapi-check", "Check connection", "primary");
            else if (result.CanRepair() && !DifferentInstallationRunning(result))
                actions = Button("statsapi-fix", result.repair == StatsApiConfig::RepairState::Failed ? "Try again" : "Set up live stats", "primary");
            else if (result.status == StatsApiConfig::Status::NotFound && result.installations.empty())
                actions = Button("statsapi-check", "Check again", "primary") + Button("statsapi-browse", "Choose file...", "ghost");
            if (checked) actions += pageButton(troubleshootingPage, result.installations.empty() && result.path.empty() ? "Troubleshooting" : "Change installation");
        }
        if (!result.path.empty())
            out << "<div class='setting-help'>Selected: " << Escape(InstallationLabel(result.path, result.launcher)) << "</div>";
        step(advice.title, DifferentInstallationRunning(result) ? "A different copy is running. Check the installation before repairing it." : advice.help, actions);
    } else if (!config.onboarding_layout_chosen) {
        step("Start Rocket League", "Join a match to start recording. You can change the layout at any time.", pageButton(cardsPage, "Choose layout"));
    } else {
        step("Start Rocket League", verified ? "Game data verified earlier. Finish a match to save your result in History." : "Join a match to check the live connection.");
    }
    out << "</div>";
    return out.str();
}
