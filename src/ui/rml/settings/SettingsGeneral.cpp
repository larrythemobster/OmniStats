#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include "ui/rml/settings/SettingsPages.hpp"
#include <commdlg.h>

#include "core/config/AppVersion.hpp"
#include "core/accounts/AccountManager.hpp"
#include "utils/Storage.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "database/DatabaseManager.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include "network/mmr/MmrService.hpp"
#include "ui/Formatting.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/backend/RmlInputWin32.hpp"
#include "ui/rml/widgets/RmlMmrGraphLines.hpp"

#include "ui/rml/controller/RmlUiHelpers.hpp"

using namespace RmlUiDetail;

std::string SettingsPages::RenderGeneral(const ConfigData& config) {
    std::ostringstream out;
    out << SectionStart("Display mode")
        << SelectRow("display_mode", "Use OmniStats as", "", {{"overlay", "In-game overlay"}, {"dashboard", "Second-monitor dashboard"}}, config.second_monitor_mode ? "dashboard" : "overlay")
        << ToggleControl("require_rl_focus", "Only show while Rocket League is active",
                         config.second_monitor_mode ? "Hides the dashboard when Rocket League isn't running." : "Hides the overlay when you tab out of Rocket League.",
                         config.require_rl_focus)
        << SectionEnd();

    const std::string summaryHelp = "Displays the result and match statistics for " +
                                    std::to_string(std::clamp(config.match_summary_seconds, 5, 60)) + " seconds.";
    out << SectionStart("Match behavior")
        << ToggleControl("show_match_summary", "Show post-match summary", summaryHelp, config.show_match_summary)
        << ToggleControl("show_running_indicator", "Show running indicator", "A small badge that shows the overlay is running.", config.show_running_indicator)
        << SectionEnd();
    return out.str();
}

std::string SettingsPages::RenderSeasons(const ConfigData& config) {
    std::ostringstream out;
    out << SectionStart("Seasons")
        << ToggleControl("show_season_countdown", "Season countdown", "Shows time left in the dashboard top bar.", config.show_season_countdown)
        << SelectRow("season_reminder_days", "End-of-season reminder", "A short note between matches when the season is almost over.",
                     {{"0", "Off"}, {"3", "3 days before"}, {"7", "7 days before"}, {"14", "14 days before"}}, std::to_string(config.season_reminder_days))
        << ToggleControl("season_reward_reminders", "Remind me about rewards", "Only when you still need wins for your season rewards.", config.season_reward_reminders)
        << ToggleControl("show_season_recap", "Season recap", "Opens your final season card when the new season starts.", config.show_season_recap)
        << ToggleControl("group_history_by_season", "Group history by season", "Adds season filters to match history.", config.group_history_by_season)
        << SectionEnd();
    return out.str();
}

std::vector<SelectOption> RmlUiController::IdentityOptions() const {
    std::vector<SelectOption> options = {{"", "Auto-detect"}};
    std::set<std::string> seen;
    const auto selectableIdentity = [&](const std::string& id) {
        return !id.empty() && (id.rfind("Unknown|", 0) != 0 || id == m_config.last_primary_id);
    };
    for (const auto& id : m_config.known_primary_ids)
        if (selectableIdentity(id)) seen.insert(id);
    for (const auto& [id, p] : m_snap.live->roster)
        if (selectableIdentity(id)) seen.insert(id);
    std::unordered_map<std::string, std::string> savedNames;
    if (m_accountsService) {
        const auto accounts = m_accountsService->GetSnapshot();
        for (const auto& account : accounts.accounts)
            if (!account.record.lastKnownName.empty())
                savedNames.emplace(account.record.primaryId, account.record.lastKnownName);
        for (const auto& candidate : m_accountsService->ImportCandidates())
            if (!candidate.lastKnownName.empty())
                savedNames.emplace(candidate.identity.primaryId, candidate.lastKnownName);
    }
    for (const auto& id : seen) {
        std::string label = id;
        if (auto it = m_snap.live->roster.find(id); it != m_snap.live->roster.end() && !it->second.name.empty()) {
            label = it->second.name;
        } else if (const auto identity = TrackedAccounts::FromPrimaryId(id)) {
            if (auto name = savedNames.find(identity->primaryId); name != savedNames.end())
                label = name->second;
        }
        options.push_back({id, std::move(label)});
    }
    return options;
}
