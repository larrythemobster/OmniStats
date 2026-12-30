#pragma once

// Data model behind resources/rml/onboarding.rml, the first-run wizard:
// Stats API connection, layout, live ranks account, optional services, and Rocket League account.

#include <RmlUi/Core/DataModelHandle.h>
#include <RmlUi/Core/Types.h>
#include <string_view>

#include "core/config/Config.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "network/api/DeviceAuthFlow.hpp"

namespace Rml {
    class Context;
}

struct UiStatus;

class OnboardingView {
  public:
    static int StepCount();
    static std::string InstallationLabel(std::string_view path, std::string_view launcher);
    static std::string InstallationChoices(const StatsApiConfig::CheckResult& result, bool showPaths);
    static bool DifferentInstallationRunning(const StatsApiConfig::CheckResult& result);
    bool UpdateChoices(const StatsApiConfig::CheckResult& result);
    const std::string& Choices() const {
        return m_choices;
    }
    static std::string SettingsHint(const ConfigData& config);
    static constexpr int kLayoutStep = 1;
    static constexpr int kRanksStep = 2;
    static constexpr int kAccountStep = 4;

    // Must run before onboarding.rml is loaded.
    bool Create(Rml::Context* context);
    void Reset();

    int Step() const {
        return m_step;
    }
    void SetStep(int step);
    void Refresh(const ConfigData& config, const StatsApiConfig::CheckResult& statsApi, bool statsApiChecked,
                 StatsApiConfig::Connection connection, bool accountDetected, const AccountStatusSnapshot& account = {});

    std::string RenderChecklist(const ConfigData& config, const UiStatus& status, int cardsPage, int troubleshootingPage) const;
    void ShowFirstMatchSaved(bool show) {
        m_showFirstMatchSaved = show;
    }
    bool FirstMatchSaved() const {
        return m_showFirstMatchSaved;
    }
    void ToggleStatsPath();

    void ToggleFallback();
    void SetShowFallback(bool show);
    bool ShowFallback() const {
        return m_accountShowFallback;
    }

  private:
    template <typename T>
    void Set(T& field, T value, const char* name);

    Rml::DataModelHandle m_handle;
    bool m_bound = false;
    bool m_showFirstMatchSaved = false;

    int m_step = 0;
    Rml::String m_stepTitle;
    Rml::String m_statsStatus;
    Rml::String m_statsInstallation;
    std::string m_choices;
    bool m_statsChoices = false;
    bool m_showStatsPath = false;
    Rml::String m_statsPath;
    Rml::String m_statsMessage;
    bool m_statsOk = false;
    bool m_statsCanFix = false;
    bool m_statsRepairing = false;
    bool m_secondMonitor = false;
    bool m_consentRequired = true;
    bool m_mmrTracking = false;
    bool m_discordAvailable = OMNISTATS_ENABLE_DISCORD != 0;
    bool m_discord = false;
    bool m_crashReports = false;
    bool m_autoUpdates = false;
    bool m_omninetAvailable = true;
    int m_totalSteps = 5;
    Rml::String m_identityHint;
    Rml::String m_shortcuts;
    bool m_accountSignedIn = false;
    bool m_accountAwaiting = false;
    bool m_accountMigrating = false;
    bool m_accountHasError = false;
    bool m_accountShowFallback = false;
    bool m_customApiEnabled = false;
    Rml::String m_accountDisplayName;
    Rml::String m_accountStatus;
    Rml::String m_accountUserCode;
};
