#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Transform.h>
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
#include "ui/rml/controller/UiMotion.hpp"
#include "ui/streaming/StreamingUrls.hpp"
#include "ui/rml/presenters/ReleaseBanners.hpp"
#include "ui/rml/settings/SettingsNavigationMotion.hpp"
#include "ui/rml/services/ShortcutBindings.hpp"
#include "ui/rml/settings/SettingsPages.hpp"
#include "network/api/AccountClient.hpp"

using namespace RmlUiDetail;

namespace {
    bool SameSettingsElement(Rml::Element* current, Rml::Element* desired) {
        if (current->GetTagName() != desired->GetTagName()) return false;
        if (desired->IsClassSet("settings-page"))
            return current->GetAttribute<int>("data-page", -1) == desired->GetAttribute<int>("data-page", -1);
        if (desired->GetTagName() == "button" && (current->IsClassSet("search-result") || desired->IsClassSet("search-result"))) {
            if (current->IsClassSet("search-result") != desired->IsClassSet("search-result")) return false;
            for (const char* key : {"data-page", "data-group", "data-card", "data-shortcut"})
                if (current->GetAttribute<Rml::String>(key, "") != desired->GetAttribute<Rml::String>(key, "")) return false;
        }
        for (const char* key : {"id", "data-setting", "data-action", "data-preview-key"}) {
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

        // A changed preview is replaced as a unit: removing inline styles does not reset old stack geometry.
        if (desired->HasAttribute("data-preview-key")) return;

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

void RmlUiController::RefreshLayoutPreview(DashboardLayout::WidgetId moved) {
    auto* root = Root("settings-root");
    auto* preview = root->QuerySelector(".layout-preview");
    if (!preview) return;
    const bool cards = m_settingsPage == SettingsPage::Cards;
    auto* names = root->QuerySelector(cards ? ".card-list" : ".layout-summary");
    std::ostringstream summary;
    const auto legend = SettingsPages::RenderCardLegend(summary, m_config, m_snap.accountSignedIn, cards);
    auto replacement = m_document->CreateElement("div");
    replacement->SetInnerRML(SettingsPages::RenderLayoutMap(m_config, legend, m_width, m_height, m_dpiScale, m_snap.accountSignedIn));
    if (m_context->IsThemeActive("motion") && !UiMotion::Full(m_context)) {
        if (auto* block = replacement->QuerySelector(".layout-block[data-card='" + WidgetDomId(moved) + "']"))
            block->SetClass("landed", true);
    }
    preview->GetParentNode()->ReplaceChild(replacement->RemoveChild(replacement->GetFirstChild()), preview);
    SetElementRml(names, std::move(summary).str(), true);
}

void RmlUiController::RebuildSettings(std::optional<uint64_t> settingsHash) {
    m_deferredSettingsRefresh = false;
    m_layoutDrag.CancelPreviewDrag();
    m_lastSettingsHash = settingsHash ? *settingsHash : SettingsHash(false);
    auto* root = Root("settings-root");
    if (!root || !m_document) return;
    const bool fullMotion = UiMotion::Full(m_context);
    auto* oldPage = root->QuerySelector(".settings-page");
    const auto previousPage = oldPage ? static_cast<SettingsPage>(oldPage->GetAttribute<int>("data-page", -1)) : m_settingsPage;
    const bool pageChanged = previousPage != m_settingsPage;
    const float scrollTop = oldPage && !pageChanged ? oldPage->GetScrollTop() : 0.f;
    auto* oldNav = root->QuerySelector(".settings-nav");
    const float navScrollTop = oldNav ? oldNav->GetScrollTop() : 0.f;
    std::ostringstream content;
    switch (m_settingsPage) {
    case SettingsPage::Display:
        if (m_state) content << m_onboarding.model.RenderChecklist(m_config, *m_state->status, static_cast<int>(SettingsPage::Cards), static_cast<int>(SettingsPage::Troubleshooting));
        content << SettingsPages::RenderGeneral(m_config, m_width, m_height, m_dpiScale, m_snap.accountSignedIn);
        break;
    case SettingsPage::More: {
        const auto destination = [&](SettingsPage page, const char* details) {
            content << "<button class='settings-destination ghost' data-action='settings-page' data-page='" << static_cast<int>(page) << "'>"
                    << "<span class='setting-name'>" << Escape(SettingsPageName(page)) << "</span>"
                    << "<span class='setting-help grow'>" << Escape(details) << "</span><span class='destination-arrow'>&#x203A;</span></button>";
        };
        content << "<div class='settings-directory'>";
        destination(SettingsPage::Statistics, "Session stats, live roster and lobby ranks");
        destination(SettingsPage::Formatting, "Speed units and rank numerals");
        destination(SettingsPage::Reminders, "Seasons, rewards and tournaments");
        destination(SettingsPage::Replays, "Saving, local analysis and uploads");
        destination(SettingsPage::Streaming, "OBS sources, player names and network");
        content << "</div>" << SettingsPages::RenderBehavior(m_config);
        break;
    }
    case SettingsPage::Cards:
        content << SettingsPages::RenderCards(m_config, m_showCardDetails, m_snap.accountSignedIn, m_width, m_height, m_dpiScale);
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
        content << SettingsPages::RenderData(m_config, m_snap.detailedStatsSummary.value.get(), m_backgroundTaskService.IsRunning(), m_backups);
        break;
    case SettingsPage::Troubleshooting:
        content << SettingsPages::RenderTroubleshooting(m_config, m_state, m_statsApiPathError, m_openSettingsGroups.contains("statsapi"));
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
                << ActionRow("Restore defaults", m_settingsPage == SettingsPage::Statistics ? "Resets all Statistics tabs. Your layouts and match history are kept." : "Resets preferences on this page only. Your accounts, layouts and match history are kept.",
                             Button("settings-reset-page", "Reset this page", "ghost"))
                << SectionEnd();
    }

    const float rmlScale = SanitizedScale(m_dpiScale) * SanitizedUiScale(m_config.ui_scale);
    const float logicalWidth = static_cast<float>(m_width) / std::max(rmlScale, 0.01f);
    const bool compactViewport = logicalWidth <= 850.0f;
    const float settingsWidth = compactViewport ? static_cast<float>(m_width) * 0.96f
                                                : std::min(900.0f * rmlScale, static_cast<float>(m_width) * 0.94f);
    const auto banners = RenderReleaseBanners(m_state, m_remoteConfig.get());
    const float settingsHeight = compactViewport ? static_cast<float>(m_height) * 0.94f
                                                 : std::min(650.f * rmlScale, static_cast<float>(m_height) * 0.92f);
    if (!m_settingsPositioned) {
        m_settingsX = std::max(0.0f, (static_cast<float>(m_width) - settingsWidth) * 0.5f);
        m_settingsY = (static_cast<float>(m_height) - settingsHeight) * 0.5f;
    } else {
        m_settingsX = std::clamp(m_settingsX, 0.0f, std::max(0.0f, static_cast<float>(m_width) - settingsWidth));
        m_settingsY = std::clamp(m_settingsY, 0.0f, std::max(0.0f, static_cast<float>(m_height) - settingsHeight));
    }
    const float settingsLeftDp = m_settingsX / std::max(rmlScale, 0.01f);
    const float settingsTopDp = m_settingsY / std::max(rmlScale, 0.01f);

    std::ostringstream out;
    const bool preview = m_themeEditor.Pending() || !m_themeEditor.m_invalidColors.empty();
    const auto saveState = Config::GetSaveState();
    const bool firstResult = m_config.onboarding_checklist_pending && m_onboarding.model.FirstMatchSaved();
    out << "<div class='settings-window' style='left:" << settingsLeftDp << "dp;top:" << settingsTopDp << "dp'>"
        << "<div class='settings-header row' data-action='settings-drag'>"
        << "<div class='settings-identity row'><img class='brand-logo' src='res://images/Logo.png'/><div class='brand-title'>Settings</div></div>"
        << "<div class='grow'><div class='settings-page-title'>" << Escape(SettingsPageName(m_settingsPage)) << "</div>"
        << "<div class='label' id='settings-save-status' data-save-state='" << static_cast<int>(saveState) << "'>";
    switch (saveState) {
    case Config::SaveState::Saving:
        out << "Saving...";
        break;
    case Config::SaveState::Saved:
        out << "Saved";
        break;
    case Config::SaveState::Failed:
        out << "<span class='loss'>Only changed for this session.</span>";
        break;
    case Config::SaveState::Blocked:
        out << "<span class='loss'>Settings file unavailable. Restart to retry.</span>";
        break;
    }
    if (preview) out << " · Apply to keep preview colors.";
    if (m_state) {
        using Connection = StatsApiConfig::Connection;
        const auto connection = m_state->status->statsApiConnection.load(std::memory_order_relaxed);
        if (connection == Connection::Receiving)
            out << (m_config.onboarding_checklist_pending && !firstResult ? " · Receiving game data. Finish this match." : " · Receiving game data");
        else if (connection == Connection::WaitingForData)
            out << " · Connected. Waiting for game data.";
        else
            out << " · Waiting for Rocket League";
    }
    out << "</div></div>";
    if (saveState == Config::SaveState::Failed) out << Button("retry-settings-save", "Retry", "primary compact");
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
    out << "</div><div id='first-match-result'>";
    if (firstResult) {
        out << "<div class='row wrap gap-sm' style='padding:6dp 12dp'>"
            << "<div class='grow'><div class='setting-name'>First match saved</div>";
        if (m_config.onboarding_skipped)
            out << "<div class='setting-help'>Setup skipped. " << Escape(OnboardingView::SettingsHint(m_config)) << "</div>";
        out << "</div>"
            << Button("onboarding-first-result", m_dbManager && m_dbManager->FirstRecordedMatchId() > 0 ? "Open result" : "View history", "primary")
            << Button("onboarding-dismiss-result", "Dismiss", "ghost") << "</div>";
    }
    out << "</div><div class='settings-body'><div class='settings-sidebar'>"
        << "<div class='settings-search-row'><input class='text settings-search' type='text' data-setting='settings_search' placeholder='Find a setting   Ctrl+F' value='"
        << Escape(m_settingsSearch) << "'/>";
    if (!m_settingsSearch.empty()) out << Button("settings-search-clear", "Clear", "ghost compact");
    out << "</div><div class='settings-nav'>";
    using Group = SettingsPages::StatGroup;
    enum Section { Main,
                   More,
                   Support };
    struct NavEntry {
        SettingsPage page;
        Section section;
        const char* keywords;
        Group tab = Group::Session;
    };
    static constexpr NavEntry pages[] = {
        {SettingsPage::More, More, "app behavior focus running indicator startup launch windows automatic updates post match summary"},
        {SettingsPage::Display, Main, "general quick setup in-game overlay dashboard monitor display mode shortcut checklist presets position"},
        {SettingsPage::Cards, Main, "widgets cards move positions drag layout resize visibility overlay fit on one screen balance dashboard columns show hide during goal replays key held presets competitive analyst streamer minimal custom"},
        {SettingsPage::Appearance, Main, "themes presets colors colours accent dark light fonts card text size scale ui typography animations motion transitions compact dashboard tiles 3d raised edges shading depth bevel flat import export advanced hex saved custom manage load copy code reset delete"},
        {SettingsPage::Controls, Main, "keyboard controller shortcuts hotkeys keybind bindings gamepad settings menu"},
        {SettingsPage::Ranks, Main, "mmr ranks graph lifetime session playlist category rank progress follow extra playlists hoops rumble dropshot snow day heatseeker"},
        {SettingsPage::Statistics, More, "session stats record goals saves demos assists boost participation recap reset mmr change"},
        {SettingsPage::Statistics, More, "stats lobby ranks columns playlists 1v1 2v2 3v3 casual tournament tourney", Group::Ranks},
        {SettingsPage::Statistics, More, "stats live match roster rank icons playlist account wins player streaks losses", Group::Roster},
        {SettingsPage::Statistics, More, "stats other cards details previous games longest loss streaks gamemode breakdown scope 1v1 2v2 3v3", Group::Details},
        {SettingsPage::Formatting, More, "units formatting speed mph kph kilometers miles crossbar force roman numerals"},
        {SettingsPage::Reminders, More, "season tournament reminders reward countdown region schedule sound"},
        {SettingsPage::Replays, More, "replay saving ballchasing uploads api token visibility private public unlisted filter ranked wins queue auto-save key local analysis analyze boost pads positioning field maps"},
        {SettingsPage::Streaming, More, "obs browser source streaming broadcast twitch youtube lan dual second pc overlay port network server firewall private key widget playlist stats style font text size color colour layout theme vertical opacity title hide player names"},
        {SettingsPage::Accounts, Support, "identity sign in login epic steam tracker live ranks "
#if OMNISTATS_ENABLE_DISCORD
                                          "discord rich presence "
#endif
                                          "devices rocket league camera preset settings import export pro subscription"},
        {SettingsPage::DataSupport, Support, "privacy diagnostics crash reports share sharing match summaries history database local data folder import export backups weekly restore merge delete deletion"},
        {SettingsPage::Troubleshooting, Support, "stats api connection port path ini repair debug logs diagnostics help discord support bundle"},
    };
    std::vector<std::string> terms;
    const auto searchText = ToLower(m_settingsSearch);
    std::istringstream query(searchText);
    for (std::string word; query >> word;)
        terms.push_back(std::move(word));
    const bool searching = !terms.empty();
    const auto shortcut = searching ? ShortcutBindings::Find(m_config, searchText) : BindCaptureTarget::None;
    const auto activeClass = !fullMotion || searching ? "active" : "active has-ink";
    const auto ink = !fullMotion || searching ? "" : "<span class='settings-rail-ink'></span>";
    const auto pageButton = [&](const NavEntry& entry, bool selected) {
        out << "<button class='" << (searching ? "search-result " : "") << (selected ? activeClass : "") << "' data-action='settings-page' data-page='" << static_cast<int>(entry.page) << "'";
        if (searching && entry.page == SettingsPage::Statistics) out << " data-group='" << static_cast<int>(entry.tab) << "'";
        if (searching && entry.page == SettingsPage::Controls)
            out << " data-shortcut='" << static_cast<int>(shortcut) << "'";
        const bool fonts = searching && searchText.find("font") != std::string::npos;
        out << ">" << (fonts && entry.page == SettingsPage::Streaming ? "OBS font" : fonts && entry.page == SettingsPage::Appearance ? "App fonts"
                                                                                                                                     : Escape(SettingsPageName(entry.page)))
            << (selected ? ink : "") << "</button>";
    };
    if (searching) {
        SettingsPage previous = SettingsPage::Count;
        int results = 0;
        const auto card = SettingsPages::FindCardByName(searchText, m_config.second_monitor_mode);
        if (card) {
            out << "<button class='search-result card-result" << (m_searchSelection == 0 ? " active" : "")
                << "' data-action='settings-page' data-page='" << static_cast<int>(SettingsPage::Cards)
                << "' data-card='" << WidgetDomId(*card) << "'>" << Escape(DashboardLayout::GetWidgetDisplayName(*card)) << "</button>";
            ++results;
        }
        for (const auto& entry : pages) {
            if (card && entry.page == SettingsPage::Cards) continue;
            if (entry.page == previous) continue;
            auto haystack = ToLower(std::string(SettingsPageName(entry.page)) + " " + entry.keywords);
            if (!(entry.page == SettingsPage::Controls && shortcut != BindCaptureTarget::None) &&
                !std::all_of(terms.begin(), terms.end(), [&](const auto& word) { return haystack.find(word) != std::string::npos; })) continue;
            previous = entry.page;
            pageButton(entry, results++ == m_searchSelection);
        }
        out << "<div class='setting-help settings-nav-hint'>"
            << (results == 0 ? "No matches. Try font or replay, or press Esc to clear." : results == 1 ? "Enter to open. Esc to clear."
                                                                                                       : "Use the arrow keys, then Enter. Esc clears search.")
            << "</div>";
    } else {
        bool secondary = false;
        for (const auto& entry : pages) {
            if (entry.section == Main) pageButton(entry, entry.page == m_settingsPage);
            if (entry.section == More && entry.page == m_settingsPage) secondary = true;
        }
        out << "<button class='settings-more " << (secondary ? activeClass : "") << "' data-action='settings-more'>"
            << "<span>" << SettingsPageName(SettingsPage::More) << "</span>"
            << "<span class='settings-more-hint'>Startup, replays, OBS</span>" << (secondary ? ink : "") << "</button>"
            << "</div><div class='settings-support'>";
        for (const auto& entry : pages)
            if (entry.section == Support) pageButton(entry, entry.page == m_settingsPage);
    }
    out << "</div></div><div class='settings-stage'><div class='settings-page' data-page='" << static_cast<int>(m_settingsPage) << "'>"
        << banners << content.view() << "</div></div></div><div class='settings-footer'>"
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
    const bool focusCancel = (m_confirmDeleteHistory || m_confirmRestore) &&
                             (!root->QuerySelector(".data-review") ||
                              (m_historyReviewError.empty() && root->QuerySelector("[data-action='retry-history-review']")));
    if (m_confirmDeleteHistory) {
        const auto reviewHeight = std::max(80.f, settingsHeight / std::max(rmlScale, 0.01f) - 110.f);
        out << "<div class='confirm-backdrop data-review'><div class='card privacy-dialog' style='padding:16dp'>"
            << "<div class='card-title loss'>Delete history on this PC?</div>"
            << "<div class='history-review' style='max-height:" << reviewHeight
            << "dp;overflow-y:auto;overflow-wrap:break-word;font-size:13dp;line-height:1.45'>";
        if (m_historyReview) {
            const auto& counts = m_historyReview->records;
            out << "<div class='setting-name' style='margin-top:6dp'>Removed</div>"
                << "<div>Matches: " << counts.matches << " · Sessions: " << counts.sessions
                << " · Imported encounters: " << counts.encounters << "</div>"
                << "<div>Coaching reports: " << counts.reports << " · Challenges: " << counts.challenges
                << " · Pending saves: " << m_historyReview->unsavedMatches << "</div>"
                << "<div>Saved player identity and local match summaries.</div>"
                << "<div class='setting-name' style='margin-top:10dp'>Kept</div>"
                << "<div>Notes: " << counts.notes << " · Tags: " << counts.tags << " · Rank goals: " << counts.rankGoals << "</div>"
                << "<div>Tracked accounts: " << counts.trackedAccounts << " · Replay upload records: " << counts.uploads << "</div>"
                << "<div>Settings, service tokens, replay files, manual backups and exports. Online data won't change.</div>"
                << "<div class='setting-name' style='margin-top:10dp'>Automatic files to delete: " << m_historyReview->copies.size() << "</div>";
            for (const auto& file : m_historyReview->copies)
                out << "<div>" << Escape(file) << "</div>";
            out << "<div style='margin-top:8dp'>You can't undo this deletion.</div>";
        } else if (!m_historyReviewError.empty()) {
            out << "<div>" << Escape(m_historyReviewError) << "</div>"
                << "<div style='margin-top:8dp'>If a file is in use, close the program using it before you review again.</div>";
        } else {
            out << "<div>Checking records and automatic copies...</div>";
        }
        out << "</div><div class='row wrap gap-sm' style='margin-top:12dp'>" << Button("cancel-delete-history", "Cancel", "ghost");
        if (m_historyReview)
            out << Button("confirm-delete-history", "Delete history", "danger");
        else if (!m_historyReviewError.empty())
            out << Button("retry-history-review", "Review again", "primary");
        out << "</div></div></div>";
    }
    if (m_confirmRotateKey) {
        out << "<div class='confirm-backdrop'><div class='card' style='width:470dp'><div class='card-title'>Replace your source key?</div><div class='setting-help'>Every browser source you already added to OBS stops working until you copy its new URL. Do this if someone else has seen one of your URLs.</div><div class='row gap-sm' style='margin-top:12dp'>" << Button("confirm-rotate-key", "Replace key", "danger") << Button("cancel-rotate-key", "Cancel", "ghost") << "</div></div></div>";
    }
    if (m_confirmRestore) {
        out << "<div class='confirm-backdrop data-review'><div class='card privacy-dialog' style='padding:16dp;font-size:13dp;line-height:1.45'>"
            << "<div class='card-title'>Restore this backup?</div>"
            << "<div class='setting-name'>" << Escape(SettingsPages::BackupDescription(*m_confirmRestore)) << "</div>"
            << "<div style='overflow-wrap:break-word'>" << Escape(m_confirmRestore->name) << "</div>"
            << "<div style='margin-top:10dp'>OmniStats saves a copy of your current database, then replaces it with this backup. "
            << "Match history, notes, tracked accounts and upload records will return to this date. App preferences won't change.</div>"
            << "<div class='row wrap gap-sm' style='margin-top:12dp'>" << Button("cancel-restore-backup", "Cancel", "ghost")
            << Button("confirm-restore-backup", "Restore and restart", "primary") << "</div></div></div>";
    }
    const bool opening = !m_lastShowMenu && root->IsClassSet("window-entering");
    const bool navigating = fullMotion && pageChanged && !opening;
    SettingsNavigationMotion::RailBox previousRail;
    float direction = 0.f;
    if (!root->GetFirstChild()) {
        SetRootRml("settings-root", out.str());
    } else {
        auto desired = m_document->CreateElement("div");
        desired->SetInnerRML(out.str());
        const bool wasRebuilding = m_rebuildingUi;
        m_rebuildingUi = true;
        m_systemInterface.BeginCursorUpdate();
        if (navigating) {
            const auto order = [](SettingsPage page) {
                int index = 0;
                for (const auto section : {Main, More, Support}) {
                    for (const auto& entry : pages) {
                        if (entry.section != section) continue;
                        if (entry.page == page) return index;
                        ++index;
                    }
                }
                return index;
            };
            direction = order(m_settingsPage) > order(previousPage) ? 1.f : -1.f;
            previousRail = SettingsNavigationMotion::CaptureRail(*root);
        }
        UpdateSettingsElement(root, desired.get(), false);
        m_pointerReplayPending = true;
        m_systemInterface.EndCursorUpdate();
        m_rebuildingUi = wasRebuilding;
        m_renderDirty = true;
    }
    if (pageChanged && !fullMotion && m_context->IsThemeActive("motion")) {
        if (auto* title = root->QuerySelector(".settings-header .settings-page-title")) {
            const auto start = Rml::Transform::MakeProperty({Rml::Transforms::TranslateX(6.f * rmlScale)});
            const auto end = Rml::Transform::MakeProperty({Rml::Transforms::TranslateX(0.f)});
            title->Animate(Rml::PropertyId::Transform, end, 0.15f, Rml::Tween::Quartic, 1, false, 0.f, &start);
        }
    }
    m_document->UpdateDocument();
    if (focusCancel) {
        if (auto* cancel = root->QuerySelector(m_confirmRestore ? "[data-action='cancel-restore-backup']" : "[data-action='cancel-delete-history']"))
            cancel->Focus();
    }
    if (m_settingsPage == SettingsPage::Appearance) m_themeEditor.RefreshStatus();
    if (auto* page = root->QuerySelector(".settings-page")) {
        page->SetScrollTop(scrollTop);
        if (navigating) UiMotion::Slide(*page, 8.f * direction, 0.f, 0.14f);
    }
    if (auto* nav = root->QuerySelector(".settings-nav")) nav->SetScrollTop(searching ? 0.0f : navScrollTop);
    if (navigating) SettingsNavigationMotion::MoveRail(*root, previousRail);
    if (m_layoutMotion.Pending()) m_layoutMotion.Play(root);
}
