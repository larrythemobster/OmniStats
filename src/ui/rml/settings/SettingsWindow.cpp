#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <shobjidl.h>
#include <commdlg.h>

#include "core/config/AppVersion.hpp"
#include "utils/Storage.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "core/pro/EntitlementService.hpp"
#include "database/DatabaseManager.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include <memory>
#include <mutex>
#include <string>
#include "ui/Formatting.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/backend/RmlInputWin32.hpp"
#include "ui/rml/widgets/RmlMmrGraphLines.hpp"

#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/streaming/StreamingUrls.hpp"
#include "ui/rml/presenters/ReleaseBanners.hpp"
#include "ui/rml/settings/SettingsPages.hpp"
#include "network/api/AccountClient.hpp"

using namespace RmlUiDetail;

namespace {
    bool SameSettingsElement(Rml::Element* current, Rml::Element* desired) {
        if (current->GetTagName() != desired->GetTagName()) return false;
        for (const char* key : {"id", "data-setting", "data-action"}) {
            if (current->GetAttribute<Rml::String>(key, "") != desired->GetAttribute<Rml::String>(key, "")) return false;
        }
        return true;
    }

    void UpdateSettingsElement(Rml::Element* current, Rml::Element* desired, bool updateAttributes = true) {
        if (auto* text = dynamic_cast<Rml::ElementText*>(current)) {
            auto* newText = dynamic_cast<Rml::ElementText*>(desired);
            if (newText && text->GetText() != newText->GetText()) text->SetText(newText->GetText());
            return;
        }

        if (updateAttributes) {
            Rml::StringList removed;
            for (const auto& [name, value] : current->GetAttributes()) {
                if (!desired->HasAttribute(name) && !(current->GetTagName() == "select" && name == "value")) removed.push_back(name);
            }
            for (const auto& name : removed)
                current->RemoveAttribute(name);
            for (const auto& [name, value] : desired->GetAttributes()) {
                const auto* previous = current->GetAttribute(name);
                if (!previous || *previous != value) current->SetAttribute(name, value);
            }
        }

        if (auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(current)) {
            auto* desiredSelect = static_cast<Rml::ElementFormControlSelect*>(desired);
            const int count = desiredSelect->GetNumOptions();
            bool optionsChanged = current->GetNumChildren() != 0 || select->GetNumOptions() != count;
            int selection = -1;
            for (int i = 0; i < count; ++i) {
                auto* option = desiredSelect->GetOption(i);
                if (option->HasAttribute("selected")) selection = i;
                if (!optionsChanged) {
                    auto* existing = select->GetOption(i);
                    optionsChanged = existing->GetAttribute<Rml::String>("value", "") != option->GetAttribute<Rml::String>("value", "") ||
                                     existing->HasAttribute("disabled") != option->HasAttribute("disabled") ||
                                     existing->GetInnerRML() != option->GetInnerRML();
                }
            }
            if (optionsChanged) {
                select->RemoveAll();
                while (auto* child = current->GetFirstChild())
                    current->RemoveChild(child);
                for (int i = 0; i < count; ++i)
                    select->Add(desiredSelect->GetOption(i)->Clone());
            }
            if (selection >= 0 && select->GetSelection() != selection) select->SetSelection(selection);
            return;
        }

        int index = 0;
        int desiredIndex = 0;
        while (desiredIndex < desired->GetNumChildren()) {
            auto* next = desired->GetChild(desiredIndex);
            auto* child = index < current->GetNumChildren() ? current->GetChild(index) : nullptr;
            // Clone serializes DOM children, but text nodes and select widget options are not preserved that way.
            if (!child) {
                current->AppendChild(desired->RemoveChild(next));
            } else if (!SameSettingsElement(child, next)) {
                current->ReplaceChild(desired->RemoveChild(next), child);
            } else {
                UpdateSettingsElement(child, next);
                ++desiredIndex;
            }
            ++index;
        }
        while (current->GetNumChildren() > index) {
            current->RemoveChild(current->GetLastChild());
        }
    }
}

void RmlUiController::RebuildSettings() {
    float scrollTop = 0.0f;
    float navScrollTop = 0.0f;
    if (auto* root = Root("settings-root")) {
        if (auto* nav = root->QuerySelector(".settings-nav")) navScrollTop = nav->GetScrollTop();
        if (auto* page = root->QuerySelector(".settings-page");
            page && page->GetAttribute<int>("data-page", -1) == static_cast<int>(m_settingsPage)) {
            scrollTop = page->GetScrollTop();
        }
    }
    std::ostringstream content;
    switch (m_settingsPage) {
    case SettingsPage::Display:
        if (m_state) content << m_onboarding.model.RenderChecklist(m_config, *m_state->status, static_cast<int>(SettingsPage::Cards), static_cast<int>(SettingsPage::Troubleshooting));
        content << "<div class='quick-setup'>" << SettingsPages::RenderGeneral(m_config, m_openSettingsGroups.contains("behavior")) << "</div>"
                << "<div class='row wrap gap-sm quick-links'>";
        for (auto page : {SettingsPage::Accounts, SettingsPage::DataSupport, SettingsPage::Troubleshooting}) {
            content << "<button class='ghost' data-action='settings-page' data-page='" << static_cast<int>(page) << "'>"
                    << Escape(SettingsPageName(page)) << "</button>";
        }
        content << "</div>";
        break;
    case SettingsPage::Cards:
        content << SettingsPages::RenderCards(m_config, m_showCardDetails, m_accountClient && m_accountClient->IsSignedIn());
        break;
    case SettingsPage::Statistics:
        content << SettingsPages::RenderStatistics(m_config, m_statGroup, m_openSettingsGroups.contains("session-fields"));
        break;
    case SettingsPage::Ranks:
        content << SettingsPages::RenderRanks(m_config, m_snap);
        break;
    case SettingsPage::Reminders: {
        const bool signedIn = m_accountClient && m_accountClient->IsSignedIn();
        const auto tournaments = m_tournamentService ? m_tournamentService->Snapshot() : std::make_shared<Tournaments::ScheduleSnapshot>();
        content << SettingsPages::RenderReminders(m_config, signedIn, *tournaments)
                << SettingsPages::RenderSeasons(m_config);
        break;
    }
    case SettingsPage::Formatting:
        content << SettingsPages::RenderFormatting(m_config);
        break;
    case SettingsPage::Appearance:
        content << SettingsPages::RenderAppearance(m_themeEditor.PreviewConfig(), m_themeEditor.m_editColorKey,
                                                   m_themeEditor.m_editColorHue, m_showAdvancedAppearance, m_themeEditor.Pending(), m_themeEditor.m_nameDraft,
                                                   m_themeEditor.m_importDraft, m_themeEditor.m_message, m_themeEditor.m_messageError,
                                                   m_themeEditor.m_resetUndo.has_value(), m_themeEditor.m_openGroups, m_cardTextWidget);
        break;
    case SettingsPage::Controls:
        content << SettingsPages::RenderShortcuts(m_config, m_state, m_inputCaptureService.ActiveTarget(), m_openSettingsGroups.contains("controller"));
        break;
    case SettingsPage::Accounts: {
        const std::string activeId = EffectivePrimaryId();
        std::string activeName = "Auto-detect";
        for (const auto& option : IdentityOptions())
            if (option.value == activeId) activeName = option.label;
        const AccountStatusSnapshot accountStatus = m_accountClient ? m_accountClient->GetStatus() : AccountStatusSnapshot{};
        const EntitlementSnapshot pro = m_state && m_state->entitlements ? m_state->entitlements->Snapshot() : EntitlementSnapshot{};
        content << SectionStart("Rocket League account")
                << ActionRow("Active account", activeName, Button("accounts-open", "Choose account", "ghost"))
                << SectionEnd()
                << SettingsPages::RenderAccounts(m_config, accountStatus, m_onboarding.model.ShowFallback(), pro.IsPro())
                << SettingsPages::RenderPro(pro, accountStatus.state == AccountAuthState::SignedIn);
        break;
    }
    case SettingsPage::Replays:
        content << SettingsPages::RenderReplays(m_config, m_pendingBallchasingToken, m_showBallchasingToken, m_state, m_inputCaptureService.ActiveTarget(), m_openSettingsGroups);
        break;
    case SettingsPage::DataSupport:
        content << SettingsPages::RenderData(m_config, m_snap.detailedStatsSummary.value.get(), m_backgroundTaskService.IsRunning());
        break;
    case SettingsPage::Troubleshooting:
        content << SettingsPages::RenderTroubleshooting(m_config, m_state, m_statsApiPathError);
        break;
    case SettingsPage::Streaming:
        content << SettingsPages::RenderStreaming(m_config, m_state ? Streaming::ServerState(*m_state->status, m_config) : 0,
                                                  m_state && m_state->entitlements ? m_state->entitlements->Snapshot() : EntitlementSnapshot{}, m_openSettingsGroups);
        break;
    case SettingsPage::Count:
        break;
    }

    if (m_settingsPage == SettingsPage::Statistics || m_settingsPage == SettingsPage::Formatting ||
        m_settingsPage == SettingsPage::Reminders) {
        content << SectionStart("Defaults")
                << ActionRow("Restore defaults", m_settingsPage == SettingsPage::Statistics ? "Resets all three Statistics tabs. Your layouts and match history are kept." : "Resets preferences on this page only. Your accounts, layouts and match history are kept.",
                             Button("settings-reset-page", "Reset this page", "ghost"))
                << SectionEnd();
    }

    const float rmlScale = SanitizedScale(m_dpiScale) * SanitizedUiScale(m_config.ui_scale);
    const float logicalWidth = static_cast<float>(m_width) / std::max(rmlScale, 0.01f);
    const bool compactViewport = logicalWidth <= 850.0f;
    const float settingsWidth = compactViewport ? static_cast<float>(m_width) * 0.96f
                                                : std::min(900.0f * rmlScale, static_cast<float>(m_width) * 0.94f);
    const auto banners = RenderReleaseBanners(m_state, m_remoteConfig.get());
    const bool shortView = !compactViewport && !m_moreSettings && banners.empty() &&
                           ((m_settingsPage == SettingsPage::Display && !m_config.onboarding_checklist_pending && !m_openSettingsGroups.contains("behavior")) ||
                            (m_settingsPage == SettingsPage::Cards && !m_showCardDetails));
    const int heightDp = shortView ? 440 : 650;
    const float settingsHeight = compactViewport ? static_cast<float>(m_height) * 0.94f
                                                 : std::min(heightDp * rmlScale, static_cast<float>(m_height) * 0.92f);
    if (!m_settingsPositioned) {
        m_settingsX = std::max(0.0f, (static_cast<float>(m_width) - settingsWidth) * 0.5f);
        // Leave room below Quick setup so the navigation rail stays under the pointer on expansion.
        const float expandedHeight = compactViewport ? settingsHeight : std::min(650.0f * rmlScale, static_cast<float>(m_height) * 0.92f);
        m_settingsY = (static_cast<float>(m_height) - expandedHeight) * 0.5f;
    } else {
        m_settingsX = std::clamp(m_settingsX, 0.0f, std::max(0.0f, static_cast<float>(m_width) - settingsWidth));
        m_settingsY = std::clamp(m_settingsY, 0.0f, std::max(0.0f, static_cast<float>(m_height) - settingsHeight));
    }
    const float settingsLeftDp = m_settingsX / std::max(rmlScale, 0.01f);
    const float settingsTopDp = m_settingsY / std::max(rmlScale, 0.01f);

    std::ostringstream out;
    const bool preview = m_themeEditor.Pending() || !m_themeEditor.m_invalidColors.empty();
    out << "<div class='settings-window' style='left:" << settingsLeftDp << "dp;top:" << settingsTopDp << "dp";
    if (!compactViewport) out << ";height:" << heightDp << "dp";
    out << "'><div class='settings-header row' data-action='settings-drag'>"
        << "<div class='grow'><div class='brand-title'>Settings</div><div class='label'>"
        << (preview ? "Color preview. Apply to keep it. Other changes save automatically." : m_settingsPage == SettingsPage::Appearance ? "Colors need Apply. Other changes save automatically."
                                                                                                                                        : "Changes save automatically.")
        << "</div></div>";
    if (m_state && m_state->status->updateAvailable.load()) {
        std::string ver;
        {
            std::lock_guard lock(m_state->status->updateMutex);
            ver = m_state->status->updateAvailableVersion;
        }
        const bool failed = m_state->status->updateDownloadFailed.load();
        const bool downloading = m_state->ui.updateDownloading;
        std::string label = downloading ? (ver.empty() ? "Preparing update..." : "Preparing v" + ver + "...")
                            : failed    ? (ver.empty() ? "Retry update" : "Retry update v" + ver)
                                        : (ver.empty() ? "Update available" : "Update to v" + ver);
        out << Button("update-app", label, "primary");
    }
    out << "</div><div class='settings-body'><div class='settings-sidebar'>"
        << "<div class='settings-search-row'><input class='text settings-search' type='text' data-setting='settings_search' placeholder='Find a setting   Ctrl+F' value='"
        << Escape(m_settingsSearch) << "'/>";
    if (!m_settingsSearch.empty()) out << Button("settings-search-clear", "Clear", "ghost compact");
    out << "</div><div class='settings-nav" << (m_moreSettings ? " expanded" : "") << "'>";
    using Group = SettingsPages::StatGroup;
    struct NavEntry {
        SettingsPage page;
        const char* group;
        const char* keywords;
        Group tab = Group::Session;
    };
    static constexpr NavEntry pages[] = {
        {SettingsPage::Display, "Play", "general quick setup in-game overlay dashboard monitor display mode focus startup launch windows automatic updates post match summary running indicator behavior checklist"},
        {SettingsPage::Cards, "Play", "widgets cards move positions drag layout resize visibility overlay show hide during goal replays key held presets competitive analyst streamer minimal custom"},
        {SettingsPage::Appearance, "Play", "themes presets colors colours accent dark light fonts card text size scale ui typography import export advanced hex saved custom manage load copy code reset delete"},
        {SettingsPage::Controls, "Play", "keyboard controller shortcuts hotkeys keybind bindings gamepad settings menu"},
        {SettingsPage::Ranks, "Play", "mmr ranks graph lifetime session playlist category rank progress follow extra playlists hoops rumble dropshot snow day heatseeker"},
        {SettingsPage::Statistics, "Match details", "session stats record goals saves demos assists boost participation recap reset mmr change"},
        {SettingsPage::Statistics, "Match details", "stats lobby ranks playlists icons account wins", Group::Ranks},
        {SettingsPage::Statistics, "Match details", "stats other cards details previous games longest loss streaks gamemode breakdown scope 1v1 2v2 3v3", Group::Details},
        {SettingsPage::Formatting, "Match details", "units formatting speed mph kph kilometers miles crossbar force roman numerals"},
        {SettingsPage::Reminders, "Match details", "season tournament reminders reward countdown region schedule sound"},
        {SettingsPage::Replays, "Capture", "replay saving ballchasing uploads api token visibility private public unlisted filter ranked wins queue auto-save key local analysis analyze boost pads positioning field maps"},
        {SettingsPage::Streaming, "Capture", "obs browser source streaming broadcast twitch youtube lan dual second pc overlay port network server firewall private key widget playlist stats style font text size color colour layout theme vertical opacity title hide player names"},
        {SettingsPage::Accounts, "Account and help", "identity sign in login epic steam tracker live ranks discord rich presence devices rocket league camera preset settings import export pro subscription"},
        {SettingsPage::DataSupport, "Account and help", "privacy diagnostics crash reports share sharing match summaries history database local data folder import export backup merge delete"},
        {SettingsPage::Troubleshooting, "Account and help", "stats api connection port path ini repair debug logs diagnostics help discord support bundle"},
    };
    std::vector<std::string> terms;
    std::istringstream query(ToLower(m_settingsSearch));
    for (std::string word; query >> word;)
        terms.push_back(std::move(word));
    const bool searching = !terms.empty();
    const bool showAll = !searching && m_moreSettings;
    std::string_view previousGroup = "Play";
    SettingsPage previousPage = SettingsPage::Count;
    for (const auto& entry : pages) {
        if (entry.page == previousPage) continue;
        const std::string_view group = entry.group;
        const char* name = SettingsPageName(entry.page);
        if (searching) {
            auto haystack = ToLower(std::string(name) + " " + entry.keywords);
            if (entry.page == SettingsPage::Controls) haystack += " " + ToLower(GetKeyDisplayName(m_config.key_menu));
            if (!std::all_of(terms.begin(), terms.end(), [&](const auto& word) { return haystack.find(word) != std::string::npos; })) continue;
        } else if (!showAll && group != "Play" && entry.page != m_settingsPage) {
            continue;
        }
        if (showAll && group != previousGroup) {
            if (previousGroup == "Play") out << Button("settings-more", "Show fewer", "settings-more");
            previousGroup = group;
            out << "<div class='settings-nav-group'>" << Escape(group) << "</div>";
        }
        previousPage = entry.page;
        out << "<button class='" << (entry.page == m_settingsPage ? "active" : "") << "' data-action='settings-page' data-page='" << static_cast<int>(entry.page) << "'";
        if (searching && entry.page == SettingsPage::Statistics) out << " data-group='" << static_cast<int>(entry.tab) << "'";
        out << ">" << Escape(name) << "</button>";
    }
    if (!searching && !showAll) {
        out << Button("settings-more", "All settings", "settings-more")
            << "<div class='setting-help settings-nav-hint'>Stats, units, reminders, replays and OBS</div>";
    }
    if (previousPage == SettingsPage::Count) out << "<div class='setting-help settings-no-results'>No matches. Try font or replay, or press Esc to clear.</div>";
    out << "</div></div><div class='settings-page' data-page='" << static_cast<int>(m_settingsPage) << "'>"
        << "<div class='settings-page-title'>" << Escape(SettingsPageName(m_settingsPage)) << "</div>" << banners << content.str() << "</div></div><div class='settings-footer'>"
        << Button("history-open", "History", "ghost") << Button("insights-open", "Insights", "ghost")
        << (m_proEntryVisible ? Button("pro-open", "Pro", "ghost") : "");
    if (m_settingsPage == SettingsPage::Troubleshooting) out << Button("help-discord", "Help on Discord", "ghost");
    out << "<div class='grow'></div>";
    const bool showThemeActions = preview || m_settingsPage == SettingsPage::Appearance;
    if (showThemeActions) out << Button("theme-revert", "Revert", "ghost", !preview);
    out << Button("close-settings", preview ? "Discard and close" : "Done", preview ? "ghost" : "primary");
    if (showThemeActions) out << Button("theme-apply", "Apply", "primary", !preview);
    out << "</div></div>";

    if (m_confirmReplayUploads) {
        out << "<div class='confirm-backdrop'><div class='card privacy-dialog'><div class='card-title'>Before you upload replays</div>"
            << "<div class='setting-help'>Rocket League replay files can include player names, platform IDs, match timestamps, teams, scores, gameplay events, and other participants in the match.</div>"
            << "<div class='setting-help' style='margin-top:8dp'>Only enable this if you understand that replay data leaves your PC and is handled by Ballchasing under its own terms and privacy policy.</div>"
            << "<div class='setting-help' style='margin-top:8dp'>Current visibility: <b>" << Escape(m_config.ballchasing_visibility) << "</b></div>";
        if (m_config.ballchasing_token.empty()) out << "<div class='setting-help loss' style='margin-top:8dp'>Add a Ballchasing API token before uploads can succeed.</div>";
        out << "<div class='row gap-sm' style='margin-top:12dp'>" << Button("confirm-replay-upload", "Enable uploads", "primary") << Button("cancel-replay-upload", "Cancel", "ghost") << "</div></div></div>";
    }
    if (m_confirmDeleteHistory) {
        out << "<div class='confirm-backdrop'><div class='card' style='width:470dp'><div class='card-title loss'>Delete local history and saved identity?</div><div class='setting-help'>This removes local match history and your selected account identity. Settings, service tokens, and tracked accounts in Accounts are kept. This cannot be undone.</div><div class='row gap-sm' style='margin-top:12dp'>" << Button("confirm-delete-history", "Delete", "danger") << Button("cancel-delete-history", "Cancel", "ghost") << "</div></div></div>";
    }
    auto* root = Root("settings-root");
    if (!root || !m_document) return;
    if (!root->GetFirstChild()) {
        SetRootRml("settings-root", out.str());
    } else {
        auto desired = m_document->CreateElement("div");
        desired->SetInnerRML(out.str());
        const bool wasRebuilding = m_rebuildingUi;
        m_rebuildingUi = true;
        m_systemInterface.BeginCursorUpdate();
        UpdateSettingsElement(root, desired.get(), false);
        if (m_hasPointerPosition && m_context) {
            m_context->Update();
            m_context->ProcessMouseMove(m_lastPointerX, m_lastPointerY, 0);
        }
        m_systemInterface.EndCursorUpdate();
        m_rebuildingUi = wasRebuilding;
        m_renderDirty = true;
    }
    m_document->UpdateDocument();
    if (m_settingsPage == SettingsPage::Appearance) m_themeEditor.RefreshStatus();
    if (auto* page = root->QuerySelector(".settings-page")) page->SetScrollTop(scrollTop);
    if (auto* nav = root->QuerySelector(".settings-nav")) nav->SetScrollTop(searching ? 0.0f : navScrollTop);
}
