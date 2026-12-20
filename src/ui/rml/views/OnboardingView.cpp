#include "ui/rml/views/OnboardingView.hpp"

#include "network/api/AccountClient.hpp"
#include "network/omninet/OmniNet.hpp"
#include "ui/window/KeyNames.hpp"
#include <RmlUi/Core/Context.h>

#include <algorithm>

namespace {
    const char* StepTitle(int step, bool omninetAvailable) {
        if (!omninetAvailable) {
            switch (step) {
            case 0:
                return "Connect Rocket League";
            case 1:
                return "Choose a layout";
            case 2:
                return "Optional services";
            default:
                return "Rocket League account";
            }
        }
        switch (step) {
        case 0:
            return "Connect Rocket League";
        case 1:
            return "Choose a layout";
        case 2:
            return "Connect live ranks";
        case 3:
            return "Optional services";
        default:
            return "Rocket League account";
        }
    }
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
    constructor.Bind("stats_path", &m_statsPath);
    constructor.Bind("stats_message", &m_statsMessage);
    constructor.Bind("stats_ok", &m_statsOk);
    constructor.Bind("stats_can_fix", &m_statsCanFix);
    constructor.Bind("show_restart_hint", &m_showRestartHint);
    constructor.Bind("second_monitor", &m_secondMonitor);
    constructor.Bind("mmr_tracking", &m_mmrTracking);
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
    }
    Set(m_step, newStep, "step");
    Set(m_stepTitle, Rml::String(StepTitle(m_step, OmniNet::Available())), "step_title");
}

void OnboardingView::ToggleFallback() {
    Set(m_accountShowFallback, !m_accountShowFallback, "account_show_fallback");
}

void OnboardingView::SetShowFallback(bool show) {
    Set(m_accountShowFallback, show, "account_show_fallback");
}

void OnboardingView::Refresh(const ConfigData& config, const StatsApiConfig::CheckResult& statsApi, bool statsApiChecked,
                             StatsApiConfig::Connection connection, bool accountDetected, const AccountStatusSnapshot& account) {
    using Connection = StatsApiConfig::Connection;
    const bool ok = statsApiChecked && statsApi.status == StatsApiConfig::Status::Valid;
    Set(m_statsOk, ok, "stats_ok");
    const char* okStatus = connection == Connection::Receiving        ? "Receiving Rocket League data."
                           : connection == Connection::WaitingForData ? "Connected. Waiting for the first game event."
                           : statsApi.rlRunning                       ? "Configured, but Rocket League hasn't connected."
                                                                      : "Configured. Start Rocket League to connect.";
    Set(m_statsStatus, Rml::String(!statsApiChecked ? "Checking the Stats API config..." : ok ? okStatus
                                                                                              : StatsApiConfig::GetStatusMessage(statsApi.status)),
        "stats_status");
    Set(m_statsPath, Rml::String(statsApi.path.empty() ? "Stats API config file not found" : statsApi.path), "stats_path");
    const char* notFoundHelp = "Couldn't find Rocket League automatically. Start the game and click Check again, or choose DefaultStatsAPI.ini from your Rocket League folder under TAGame\\Config.";
    Set(m_statsMessage, Rml::String(ok ? "" : statsApi.status == StatsApiConfig::Status::NotFound ? notFoundHelp
                                                                                                  : statsApi.message),
        "stats_message");
    Set(m_statsCanFix, statsApi.CanRepair(), "stats_can_fix");
    Set(m_showRestartHint, statsApi.rlRunning && connection != Connection::Receiving, "show_restart_hint");
    std::string shortcuts = "OmniStats stays in the system tray. Open Settings there";
    if (config.key_menu > 0) shortcuts += " or press " + GetKeyDisplayName(config.key_menu);
    shortcuts += ". Check your progress in Settings > Display until you save your first match.";
    if (!config.second_monitor_mode && config.key_overlay > 0)
        shortcuts += " Hold " + GetKeyDisplayName(config.key_overlay) + " in a match to see the overlay.";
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
        Rml::String(accountDetected ? "Your account was detected from a match. You can change it later in Settings > Accounts."
                                    : "Only accounts OmniStats has already seen are listed. Auto-detect works for new installs."),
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

    if (account.state == AccountAuthState::SignedIn) {
        Set(m_accountStatus,
            Rml::String("Connected as " + (account.displayName.empty() ? "OmniStats User" : account.displayName) +
                        " · Ranks: " + (config.custom_api_enabled ? "OmniStats" : "Off")),
            "account_status");
    } else if (account.state == AccountAuthState::Migrating) {
        Set(m_accountStatus, Rml::String("Upgrading account connection..."), "account_status");
    } else if (account.state == AccountAuthState::Error && !account.errorMessage.empty()) {
        Set(m_accountStatus, Rml::String(account.errorMessage), "account_status");
    } else {
        Set(m_accountStatus, Rml::String(""), "account_status");
    }
}
