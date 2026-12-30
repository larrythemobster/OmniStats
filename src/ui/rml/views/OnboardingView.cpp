#include "ui/rml/views/OnboardingView.hpp"

#include "network/api/AccountClient.hpp"
#include "network/omninet/OmniNet.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/rml/services/ShortcutBindings.hpp"
#include "ui/window/KeyNames.hpp"
#include <RmlUi/Core/Context.h>

#include <algorithm>

namespace {
    const char* StepTitle(int step, bool omninetAvailable) {
        if (step == 0) return "Connect Rocket League";
        if (step == OnboardingView::kLayoutStep) return "Choose a layout";
        if (omninetAvailable && step == OnboardingView::kRanksStep) return "Live ranks (optional)";
        if (step == (omninetAvailable ? 3 : 2)) return "Optional services";
        return "Match history";
    }
}

std::string_view RmlUiDetail::StatsApiFileName(std::string_view path) {
    const auto slash = path.find_last_of("/\\");
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

std::string OnboardingView::InstallationLabel(std::string_view path, std::string_view launcher) {
    if (path.empty()) return {};
    if (launcher.empty()) {
        auto normalized = RmlUiDetail::ToLower(std::string(path));
        std::replace(normalized.begin(), normalized.end(), '\\', '/');
        if (normalized.find("/steamapps/") != std::string::npos)
            launcher = "Steam";
        else if (normalized.find("/epic games/") != std::string::npos)
            launcher = "Epic Games";
        else
            launcher = "Rocket League";
    }
    std::string label(launcher);
    if (path.size() >= 3 && path[1] == ':' && (path[2] == '/' || path[2] == '\\')) label.append(" · ").append(path.substr(0, 2));
    label.append(" · ").append(RmlUiDetail::StatsApiFileName(path));
    return label;
}

bool OnboardingView::DifferentInstallationRunning(const StatsApiConfig::CheckResult& result) {
    return !result.runningPath.empty() && !result.path.empty() && _stricmp(result.runningPath.c_str(), result.path.c_str()) != 0;
}

std::string OnboardingView::InstallationChoices(const StatsApiConfig::CheckResult& result, bool showPaths) {
    using namespace RmlUiDetail;
    std::string choices;
    if (DifferentInstallationRunning(result))
        choices = "<div class='setting-notice'>A different copy is running. Repairs only change the selected file.</div>";
    if (result.repair == StatsApiConfig::RepairState::InProgress) return choices;
    for (size_t i = 0; i < result.installations.size(); ++i) {
        const auto& install = result.installations[i];
        if (_stricmp(install.path.c_str(), result.path.c_str()) == 0) continue;
        const bool running = _stricmp(install.path.c_str(), result.runningPath.c_str()) == 0;
        choices += "<div style='margin-top:6dp'><button class='compact' data-action='onboarding-choose-installation' data-index='" +
                   std::to_string(i) + "'>Use " + Escape(InstallationLabel(install.path, install.launcher)) +
                   (running ? " (running)" : "") + "</button>";
        if (showPaths) choices += "<div class='label mono status-path'>" + Escape(install.path) + "</div>";
        choices += "</div>";
    }
    return choices;
}

bool OnboardingView::UpdateChoices(const StatsApiConfig::CheckResult& result) {
    auto choices = InstallationChoices(result, m_showStatsPath);
    if (choices == m_choices) return false;
    m_choices = std::move(choices);
    return true;
}

std::string OnboardingView::SettingsHint(const ConfigData& config) {
    std::string hint = "Open Settings from the OmniStats icon in the system tray";
    const auto keys = ShortcutBindings::MenuHint(config);
    if (!keys.empty()) hint += " or press " + keys;
    hint += ".";
    return hint;
}

RmlUiDetail::StatsApiGuidance RmlUiDetail::DescribeStatsApi(const StatsApiConfig::CheckResult& result, bool checked, StatsApiConfig::Connection connection) {
    using Connection = StatsApiConfig::Connection;
    using Status = StatsApiConfig::Status;
    if (result.repair == StatsApiConfig::RepairState::InProgress)
        return {"Fixing the Stats API file...", "Approve the Windows permission prompt if it appears. It may be behind another window."};
    if (!checked)
        return {"Check Rocket League's settings", "OmniStats needs the game's local Stats API to record live matches."};
    if (result.path.empty() && result.installations.size() > 1)
        return {"Choose a Rocket League installation", "Select the copy you play. OmniStats checks the file before asking to change it."};
    if (result.status == Status::Valid) {
        if (connection == Connection::Receiving)
            return {"Receiving Rocket League data", "Live match tracking is working."};
        if (connection == Connection::WaitingForData)
            return {"Connected to Rocket League", "Join a match to send the first game event."};
        if (result.rlRunning)
            return {"Waiting for Rocket League to connect", "The file is ready. Restart Rocket League if you changed it while the game was open."};
        return {"Ready to connect", "Start Rocket League and join a match to check live stats."};
    }
    if (result.status == Status::ReadError)
        return {"Can't read the Stats API file", "Check that you have permission to open the file, then check again."};
    if (result.status == Status::WriteError)
        return {"Can't save the Stats API file", "Close any editor using the file and check your write permissions."};
    if (!result.CanRepair())
        return {"Stats API file not found", result.rlRunning ? "Choose the file in Rocket League's TAGame\\Config folder."
                                                             : "Start Rocket League and check again, or choose the file yourself."};

    StatsApiGuidance advice;
    if (result.repair == StatsApiConfig::RepairState::Failed) {
        advice = {"The Stats API fix didn't finish", "Try again and approve the Windows prompt. If that doesn't work, check file permissions."};
    } else {
        if (connection != Connection::Disconnected) {
            advice = {"Rocket League is connected", "Fix the Stats API file to keep live stats working after the next restart."};
        } else if (result.status == Status::DisabledPacketSendRate || result.status == Status::MissingPacketSendRate) {
            advice = {"Live match stats are off", "OmniStats can turn them on by editing Rocket League's Stats API file."};
        } else if (result.status == Status::WrongPort || result.status == Status::MissingPort) {
            advice.title = result.status == Status::WrongPort ? "Rocket League uses a different port" : "Rocket League needs a port for live stats";
            advice.help = "OmniStats can set the game's port to " + std::to_string(result.expectedPort) + ".";
        } else {
            advice = {"Rocket League needs a different update rate", "OmniStats can set the game to send 30 updates per second."};
        }
        advice.help += " Windows may ask for permission.";
    }
    if (result.rlRunning && connection == Connection::Disconnected) advice.help += " Restart Rocket League after the fix.";
    return advice;
}

int OnboardingView::StepCount() {
    return OmniNet::Available() ? 5 : 4;
}

bool OnboardingView::Create(Rml::Context* context) {
    Reset();
    if (!context) return false;
    Rml::DataModelConstructor constructor = context->CreateDataModel("onboarding");
    if (!constructor) return false;

    constructor.Bind("step", &m_step);
    constructor.Bind("total_steps", &m_totalSteps);
    constructor.Bind("omninet_available", &m_omninetAvailable);
    constructor.Bind("step_title", &m_stepTitle);
    constructor.Bind("stats_status", &m_statsStatus);
    constructor.Bind("stats_installation", &m_statsInstallation);
    constructor.Bind("stats_choices", &m_statsChoices);
    constructor.Bind("show_stats_path", &m_showStatsPath);
    constructor.Bind("stats_path", &m_statsPath);
    constructor.Bind("stats_message", &m_statsMessage);
    constructor.Bind("stats_ok", &m_statsOk);
    constructor.Bind("stats_can_fix", &m_statsCanFix);
    constructor.Bind("stats_repairing", &m_statsRepairing);
    constructor.Bind("second_monitor", &m_secondMonitor);
    constructor.Bind("mmr_tracking", &m_mmrTracking);
    constructor.Bind("discord_available", &m_discordAvailable);
    constructor.Bind("discord", &m_discord);
    constructor.Bind("crash_reports", &m_crashReports);
    constructor.Bind("auto_updates", &m_autoUpdates);
    constructor.Bind("identity_hint", &m_identityHint);
    constructor.Bind("shortcuts", &m_shortcuts);
    constructor.Bind("account_signed_in", &m_accountSignedIn);
    constructor.Bind("account_awaiting", &m_accountAwaiting);
    constructor.Bind("account_migrating", &m_accountMigrating);
    constructor.Bind("account_has_error", &m_accountHasError);
    constructor.Bind("account_show_fallback", &m_accountShowFallback);
    constructor.Bind("custom_api_enabled", &m_customApiEnabled);
    constructor.Bind("account_display_name", &m_accountDisplayName);
    constructor.Bind("account_status", &m_accountStatus);
    constructor.Bind("account_user_code", &m_accountUserCode);
    constructor.Bind("consent_required", &m_consentRequired);

    m_handle = constructor.GetModelHandle();
    m_bound = true;
    m_omninetAvailable = OmniNet::Available();
    m_totalSteps = StepCount();
    m_stepTitle = StepTitle(m_step, m_omninetAvailable);
    return true;
}

void OnboardingView::Reset() {
    m_handle = {};
    m_bound = false;
    m_showFirstMatchSaved = false;
    m_consentRequired = true;
    m_choices.clear();
    m_showStatsPath = false;
    m_accountShowFallback = false;
}

template <typename T>
void OnboardingView::Set(T& field, T value, const char* name) {
    if (field == value) return;
    field = std::move(value);
    if (m_bound) m_handle.DirtyVariable(name);
}

void OnboardingView::SetStep(int step) {
    const int newStep = std::clamp(step, 0, StepCount() - 1);
    if (newStep != m_step) {
        Set(m_accountShowFallback, false, "account_show_fallback");
        Set(m_showStatsPath, false, "show_stats_path");
    }
    Set(m_step, newStep, "step");
    Set(m_stepTitle, Rml::String(StepTitle(m_step, OmniNet::Available())), "step_title");
}

void OnboardingView::ToggleStatsPath() {
    Set(m_showStatsPath, !m_showStatsPath, "show_stats_path");
}

void OnboardingView::ToggleFallback() {
    Set(m_accountShowFallback, !m_accountShowFallback, "account_show_fallback");
}

void OnboardingView::SetShowFallback(bool show) {
    Set(m_accountShowFallback, show, "account_show_fallback");
}

void OnboardingView::Refresh(const ConfigData& config, const StatsApiConfig::CheckResult& statsApi, bool statsApiChecked,
                             StatsApiConfig::Connection connection, bool accountDetected, const AccountStatusSnapshot& account) {
    auto advice = RmlUiDetail::DescribeStatsApi(statsApi, statsApiChecked, connection);
    Set(m_statsOk, statsApiChecked && statsApi.status == StatsApiConfig::Status::Valid, "stats_ok");
    Set(m_statsStatus, Rml::String(advice.title), "stats_status");
    if (m_statsPath != statsApi.path) {
        Set(m_showStatsPath, false, "show_stats_path");
        Set(m_statsPath, Rml::String(statsApi.path), "stats_path");
    }
    Set(m_statsInstallation, InstallationLabel(statsApi.path, statsApi.launcher), "stats_installation");
    Set(m_statsChoices, !statsApi.installations.empty(), "stats_choices");
    Set(m_statsMessage, std::move(advice.help), "stats_message");
    Set(m_statsCanFix, statsApiChecked && statsApi.CanRepair(), "stats_can_fix");
    Set(m_statsRepairing, statsApi.repair == StatsApiConfig::RepairState::InProgress, "stats_repairing");

    std::string shortcuts;
    if (!config.second_monitor_mode && config.key_overlay > 0)
        shortcuts = "Hold " + GetKeyDisplayName(config.key_overlay) + " in a match to see the overlay. ";
    shortcuts += "Open Settings from the system tray";
    if (config.key_menu > 0) shortcuts += " or press " + GetKeyDisplayName(config.key_menu);
    shortcuts += " to check your progress before your first match.";
    Set(m_shortcuts, std::move(shortcuts), "shortcuts");

    Set(m_consentRequired, !Config::HasCurrentConsent(config), "consent_required");
    Set(m_secondMonitor, config.second_monitor_mode, "second_monitor");
    Set(m_mmrTracking, config.enable_mmr_tracking, "mmr_tracking");
    Set(m_discord, config.discord_rpc_enabled, "discord");
    Set(m_crashReports, config.crash_reports_enabled, "crash_reports");
    Set(m_autoUpdates, config.enable_auto_updates, "auto_updates");
    const bool omninetAvail = OmniNet::Available();
    Set(m_omninetAvailable, omninetAvail, "omninet_available");
    Set(m_totalSteps, omninetAvail ? 5 : 4, "total_steps");
    Set(m_identityHint,
        Rml::String(accountDetected ? "OmniStats detected your account in a match. You can change it later in Accounts."
                                    : "Only accounts seen in a match appear here. If yours is missing, use Auto-detect."),
        "identity_hint");

    Set(m_customApiEnabled, config.custom_api_enabled, "custom_api_enabled");

    Set(m_accountSignedIn, account.state == AccountAuthState::SignedIn, "account_signed_in");
    Set(m_accountAwaiting, account.state == AccountAuthState::AwaitingApproval, "account_awaiting");
    Set(m_accountMigrating, account.state == AccountAuthState::Migrating, "account_migrating");
    Set(m_accountHasError, account.state == AccountAuthState::Error && !account.errorMessage.empty(), "account_has_error");
    Set(m_accountUserCode, Rml::String(account.userCode), "account_user_code");
    Set(m_accountDisplayName,
        Rml::String(account.displayName.empty() ? "OmniStats User" : account.displayName),
        "account_display_name");

    if (account.state != AccountAuthState::AwaitingApproval) {
        Set(m_accountShowFallback, false, "account_show_fallback");
    }

    Set(m_accountStatus, m_accountHasError ? Rml::String(account.errorMessage) : Rml::String{}, "account_status");
}
