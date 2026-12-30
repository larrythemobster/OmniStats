#include "ui/rml/controller/RmlUiController.hpp"
#include "core/state/LiveMatchStore.hpp"

#include <RmlUi/Core.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <shellapi.h>

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "core/config/AppVersion.hpp"
#include "database/DatabaseManager.hpp"
#include "network/api/AccountClient.hpp"
#include "network/api/PollService.hpp"
#include "ui/Formatting.hpp"
#include "ui/WhatsNew.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/rml/controller/UiMotion.hpp"
#include "network/telemetry/SummaryService.hpp"
#include "network/telemetry/TelemetryManager.hpp"

using namespace RmlUiDetail;

void RmlUiController::OpenStatsApiFixIfNeeded() {
    m_statsApiStartupPending = false;
    if (!m_state || m_config.stats_api_startup_behavior == "never") return;
    auto& status = *m_state->status;
    bool hasPath;
    bool automatic;
    {
        std::lock_guard lock(status.statsApiMutex);
        if (!status.statsApiChecked.load() || status.statsApiResult.status == StatsApiConfig::Status::Valid) return;
        if (m_promptsDeferred) {
            m_statsApiStartupPending = true;
            return;
        }
        const auto& result = status.statsApiResult;
        hasPath = result.CanRepair();
        automatic = m_config.stats_api_startup_behavior == "auto_fix" && !OnboardingView::DifferentInstallationRunning(result) &&
                    !(result.path.empty() && result.installations.size() > 1);
        if (automatic) {
            if (status.statsApiAutoRepairAttempted) return;
            status.statsApiAutoRepairAttempted = true;
        }
    }
    if (automatic) {
        if (!hasPath || !CheckStatsApi(StatsApiAction::Automatic))
            ShowToast("Can't fix the Stats API. Check Settings > Troubleshooting.", Toast::Error);
        return;
    }
    SetStatsApiPrompt(hasPath ? StatsApiPrompt::Asking : StatsApiPrompt::NotFound);
}

void RmlUiController::SetStatsApiPrompt(StatsApiPrompt state) {
    m_statsApiPrompt = state;
    RebuildPromptRoot();
    m_renderDirty = true;
}

void RmlUiController::SyncPromptVisibility() {
    if (!m_state) return;
    const bool playing = m_snap.live->inMatch;
    if (m_accountOfferOpenedMenu && (playing || !m_state->ui.showMenu)) {
        m_state->ui.showMenu = false;
        m_accountOfferOpenedMenu = false;
    }
    const bool defer = playing || m_state->ui.dashboardLayoutEditMode;
    const bool changed = defer != m_promptsDeferred;
    m_promptsDeferred = defer;
    if ((changed && (m_statsApiPrompt != StatsApiPrompt::Hidden || m_sessionExpiredPrompt || m_dejaVuPrompt || m_sharePrompt || m_whatsNew || m_poll)) ||
        (m_poll && m_state->ui.showMenu != m_lastShowMenu)) {
        RebuildPromptRoot();
    }
    if (!defer && m_statsApiStartupPending) OpenStatsApiFixIfNeeded();
}

void RmlUiController::SetPromptRml(const std::string& rml) {
    auto* root = Root("prompt-root");
    if (!root) return;
    auto* open = root->GetFirstChild();
    // Answering a poll or finishing a repair redraws an open prompt, which must not replay its entrance.
    root->SetClass("prompt-entering", !open && !rml.empty());
    if (open && rml.empty() && !m_promptsDeferred) {
        if (auto* layer = Root("departing-root"))
            if (auto* closing = layer->AppendChild(root->RemoveChild(open)); !m_cardExit.Start(*closing)) layer->RemoveChild(closing);
    }
    SetRootRml("prompt-root", rml);
}

void RmlUiController::RebuildPromptRoot() {
    if (m_promptsDeferred) {
        SetPromptRml("");
        return;
    }
    if (m_statsApiPrompt == StatsApiPrompt::Hidden) {
        if (m_sessionExpiredPrompt) {
            SetPromptRml("<div class='prompt-backdrop'><div class='card prompt-card'>"
                         "<div class='row prompt-head'><img class='brand-logo' src='res://images/Logo.png'/><div class='prompt-title grow'>Sign in to OmniStats again</div></div>"
                         "<div class='prompt-body'>Your session expired or this PC was removed from your account, so player ranks can't load.</div>"
                         "<div class='prompt-detail'>Your match history is still saved on this PC.</div>"
                         "<div class='row gap-sm prompt-actions'><div class='grow'></div>" +
                         Button("session-prompt-close", "Not now", "ghost") + Button("session-sign-in", "Sign in", "primary") +
                         "</div></div></div>");
        } else if (m_whatsNew) {
            SetPromptRml(RenderWhatsNew(WhatsNew::Current(), AppVersion::Current, m_whatsNewMore));
        } else if (m_dejaVuPrompt) {
            SetPromptRml(RenderDejaVuPrompt());
        } else if (m_poll && m_state->ui.showMenu) {
            SetPromptRml(PollView::Render(*m_poll, static_cast<int64_t>(std::time(nullptr))));
        } else if (m_sharePrompt) {
            SetPromptRml("<div class='prompt-backdrop'><div class='card prompt-card'>"
                         "<div class='row prompt-head'><img class='brand-logo' src='res://images/Logo.png'/><div class='prompt-title grow'>Share match summaries?</div></div>"
                         "<div class='prompt-body'>Insights compares your stats with other players in your playlist and rank group.</div>"
                         "<div class='prompt-detail'>For ranked 1v1, 2v2 and 3v3, OmniStats sends a random install ID, a hashed match ID, the result, playlist, rank group "
                         "and stats such as boost, speed, touches and kickoffs. No names or other players' IDs.</div>"
                         "<div class='prompt-detail'>We delete summaries after 180 days. Turn sharing off any time in Settings &gt; Data &amp; privacy.</div>"
                         "<div class='prompt-detail'>We count views and both answers anonymously.</div>"
                         "<div class='row gap-sm prompt-actions'><div class='grow'></div>" +
                         Button("share-prompt-decline", "Keep sharing off", "ghost") + Button("share-prompt-accept", "Share summaries", "primary") +
                         "</div></div></div>");
        } else {
            SetPromptRml("");
        }
        return;
    }
    StatsApiConfig::CheckResult result;
    if (m_state) {
        std::lock_guard lock(m_state->status->statsApiMutex);
        result = m_state->status->statsApiResult;
    }
    std::string title;
    std::string body;
    std::string actions;
    switch (m_statsApiPrompt) {
    case StatsApiPrompt::Asking:
    case StatsApiPrompt::Failed: {
        const auto advice = DescribeStatsApi(result, true, StatsApiConfig::Connection::Disconnected);
        title = advice.title;
        body = advice.help;
        if (m_statsApiPrompt == StatsApiPrompt::Asking)
            actions = "<div class='grow'></div>" + Button("statsapi-prompt-close", "Not now", "ghost") + Button("statsapi-prompt-fix", "Set up live stats", "primary");
        else
            actions = "<div class='grow'></div>" + Button("statsapi-prompt-close", "Close", "ghost") + Button("statsapi-prompt-fix", "Try again", "primary");
        break;
    }
    case StatsApiPrompt::Repairing:
        title = "Fixing the Stats API file...";
        body = "Approve the Windows permission prompt if it appears. It may be behind another window.";
        break;
    case StatsApiPrompt::Repaired:
        title = "Stats API configured";
        body = result.rlRunning ? "Restart Rocket League so it picks up the change." : "Start Rocket League to connect.";
        actions = "<div class='grow'></div>" + Button("statsapi-prompt-close", "Done", "primary");
        break;
    case StatsApiPrompt::NotFound: {
        const auto advice = DescribeStatsApi(result, true, StatsApiConfig::Connection::Disconnected);
        title = advice.title;
        body = advice.help;
        actions = "<div class='grow'></div>" + Button("statsapi-prompt-close", "Close", "ghost") +
                  Button("statsapi-prompt-troubleshoot", "Open troubleshooting", "primary");
        break;
    }
    case StatsApiPrompt::Hidden:
        break;
    }
    std::string html = "<div class='prompt-backdrop'><div class='card prompt-card'>"
                       "<div class='row prompt-head'><img class='brand-logo' src='res://images/Logo.png'/><div class='prompt-title grow'>" +
                       Escape(title) + "</div></div><div class='prompt-body'>" + Escape(body) + "</div>";
    if (m_statsApiPrompt == StatsApiPrompt::Asking || m_statsApiPrompt == StatsApiPrompt::Failed) {
        if (OnboardingView::DifferentInstallationRunning(result))
            html += "<div class='setting-notice'>A different copy is running. This fix only changes the selected file.</div>";
        html += "<div class='prompt-path mono'>Selected: " + Escape(OnboardingView::InstallationLabel(result.path, result.launcher)) + "</div>"
                                                                                                                                       "<div id='prompt-full-path' class='label mono status-path'></div><div class='row wrap gap-sm'>" +
                Button("statsapi-prompt-path", "Show full path", "ghost compact") +
                Button("statsapi-prompt-troubleshoot", "Change installation", "ghost compact") + "</div>";
        html += ToggleControl("remember_stats_api_repair", "Allow automatic fixes at startup",
                              "Leave this off to ask before each repair.", false);
    }
    if (!actions.empty()) html += "<div class='row gap-sm prompt-actions'>" + actions + "</div>";
    SetPromptRml(html + "</div></div>");
}

bool RmlUiController::DejaVuPromptReady() const {
    if (m_dejaVuPrompt || !m_dbManager || !m_config.onboarding_completed ||
        !Config::HasCurrentConsent(m_config) || m_onboarding.IsVisible()) return false;
    if (!m_dbManager->HasDejaVuOffer(true)) return false;
    return m_dbManager->HasDejaVuOffer(TrackedAccounts::FromPrimaryId(m_config.last_primary_id).has_value());
}

void RmlUiController::CheckDejaVuPrompt() {
    if (m_promptsDeferred || !DejaVuPromptReady() || m_statsApiPrompt != StatsApiPrompt::Hidden || m_sessionExpiredPrompt || m_whatsNew) return;
    auto offer = m_dbManager->TakeDejaVuOffer(TrackedAccounts::FromPrimaryId(m_config.last_primary_id).has_value());
    if (!offer) return;
    m_dejaVuPath = std::move(offer->path);
    m_dejaVuPlayers = offer->players;
    m_dejaVuAccounts.clear();
    for (const auto& [id, name] : offer->accounts) {
        const auto identity = TrackedAccounts::FromPrimaryId(id);
        m_dejaVuAccounts.push_back({id, identity ? name + " (" + TrackedAccounts::PlatformLabel(identity->platform) + ")" : name});
    }
    std::sort(m_dejaVuAccounts.begin(), m_dejaVuAccounts.end(), [](const SelectOption& a, const SelectOption& b) {
        return _stricmp(a.label.c_str(), b.label.c_str()) < 0;
    });
    const std::string& current = m_config.last_primary_id;
    const bool currentListed = std::any_of(m_dejaVuAccounts.begin(), m_dejaVuAccounts.end(), [&](const SelectOption& o) { return o.value == current; });
    if (!currentListed) {
        // The current account has no recorded match yet, so it has no name to show.
        if (const auto identity = TrackedAccounts::FromPrimaryId(current))
            m_dejaVuAccounts.insert(m_dejaVuAccounts.begin(), {current, std::string("Current ") + TrackedAccounts::PlatformLabel(identity->platform) + " account"});
    }
    m_dejaVuAccount = m_dejaVuAccounts.front().value;
    for (const auto& option : m_dejaVuAccounts)
        if (option.value == current) m_dejaVuAccount = current;
    m_dejaVuPrompt = true;
    RebuildPromptRoot();
    m_renderDirty = true;
}

std::string RmlUiController::RenderDejaVuPrompt() const {
    std::string html =
        "<div class='prompt-backdrop'><div class='card prompt-card'>"
        "<div class='row prompt-head'><img class='brand-logo' src='res://images/Logo.png'/><div class='prompt-title grow'>Import your DejaVu history?</div></div>"
        "<div class='prompt-body'>" +
        Escape("OmniStats found BakkesMod DejaVu records for " + GroupThousands(m_dejaVuPlayers) +
               " players on this PC. Importing adds your old wins and losses with and against them to your OmniStats records.") +
        "</div><div class='prompt-detail'>OmniStats reads " + Escape(std::filesystem::path(m_dejaVuPath).filename().string()) +
        " without changing it. Choose Later to decide next time you start OmniStats.</div>";
    if (m_dejaVuAccounts.size() > 1) {
        html += "<div class='prompt-field'><div class='prompt-field-label'>Add to account</div>"
                "<div class='prompt-field-help'>DejaVu didn't save which of your accounts played, so pick one.</div>" +
                SelectControl("dejavu_account", m_dejaVuAccounts, m_dejaVuAccount) + "</div>";
    }
    html += "<div class='row gap-sm prompt-actions'>" + Button("dejavu-prompt-decline", "Don't ask again", "ghost") +
            "<div class='grow'></div>" + Button("dejavu-prompt-later", "Later", "ghost") + Button("dejavu-prompt-import", "Import", "primary") + "</div></div></div>";
    return html;
}

void RmlUiController::CheckSharePrompt() {
    if (m_onboarding.IsVisible()) m_onboardedThisRun = true;
    const bool eligible = !m_onboardedThisRun && !m_config.optin_prompt_shown && !m_config.optin_summaries &&
                          m_config.onboarding_completed && Config::HasCurrentConsent(m_config) &&
                          m_state && m_state->summaries && m_state->summaries->AcceptingShares();
    if (eligible == m_sharePrompt) return;
    if (eligible && (m_statsApiPrompt != StatsApiPrompt::Hidden || m_sessionExpiredPrompt || m_dejaVuPrompt || m_whatsNew || m_poll)) return;
    m_sharePrompt = eligible;
    if (m_promptsDeferred) return;
    RebuildPromptRoot();
    m_renderDirty = true;
}

void RmlUiController::AnswerSharePrompt(bool share) {
    if (!m_sharePrompt) return;
    m_state->summaries->RecordPrompt(share ? SummaryService::PromptEvent::Accepted : SummaryService::PromptEvent::Declined);
    Config::Update([share](ConfigData& c) {
        c.optin_prompt_shown = true;
        if (share) c.optin_summaries = true;
    });
    m_config = Config::Read();
    m_sharePrompt = false;
    RebuildPromptRoot();
    m_renderDirty = true;
    if (share) ShowToast("Match summary sharing is on. Comparisons appear in Insights > Playstyle.");
}

void RmlUiController::CheckWhatsNew() {
    if (!m_state || !m_state->ui.announceUpdates || m_whatsNew || WhatsNew::Current().empty() ||
        m_config.whats_new_seen == AppVersion::Current) return;
    // someone who just installed has nothing to compare with
    if (!m_onboardedThisRun) {
        if (m_promptsDeferred || !m_config.onboarding_completed || !(m_config.second_monitor_mode || m_state->ui.showMenu) ||
            m_statsApiPrompt != StatsApiPrompt::Hidden || m_sessionExpiredPrompt || m_dejaVuPrompt || m_sharePrompt || m_poll) return;
        m_whatsNew = true;
        RebuildPromptRoot();
        m_renderDirty = true;
    }
    Config::Update([](ConfigData& c) { c.whats_new_seen = AppVersion::Current; });
    m_config.whats_new_seen = AppVersion::Current;
}

std::string RmlUiController::RenderWhatsNew(const std::vector<WhatsNew::Change>& changes, std::string_view version, bool morePage) {
    std::string added, fixed;
    std::vector<std::pair<std::string, std::string>> areas;
    size_t more = 0;
    for (const auto& change : changes) {
        const auto detail = "<div class='whats-new-detail'>" + Escape(change.detail) + "</div>";
        const auto text = "<div class='whats-new-name'>" + Escape(change.title) + "</div>" + detail + "</div>";
        switch (change.kind) {
        case WhatsNew::Kind::New:
            added += "<div class='whats-new-tile'>" + text;
            break;
        case WhatsNew::Kind::Fix:
            fixed += "<div class='whats-new-fix'>" + text;
            break;
        case WhatsNew::Kind::More: {
            auto area = std::ranges::find(areas, change.title, &std::pair<std::string, std::string>::first);
            if (area == areas.end()) area = areas.insert(areas.end(), {change.title, {}});
            area->second += detail;
            ++more;
        }
        }
    }
    std::string html = "<div class='prompt-backdrop'><div class='card prompt-card whats-new-card'>"
                       "<div class='row whats-new-head'><img src='res://images/Logo.png'/><div class='grow'><div class='whats-new-title'>" +
                       std::string(morePage ? "More changes" : "What's new") + "</div><div class='whats-new-version'>OmniStats " +
                       Escape(std::string(version)) + "</div></div></div>";
    if (morePage) {
        html += "<div class='whats-new-body whats-new-more'>";
        for (const auto& [area, details] : areas)
            html += "<div class='whats-new-area'><div class='whats-new-name'>" + Escape(area) + "</div><div class='grow'>" + details + "</div></div>";
        html += "</div><div class='row whats-new-actions'>" + Button("whats-new-back", "Back", "ghost");
    } else {
        html += "<div class='whats-new-body'>";
        if (!added.empty()) html += "<div class='whats-new-tiles'>" + added + "</div>";
        if (!fixed.empty()) html += "<div class='whats-new-section'>Fixed and improved</div>" + fixed;
        html += "</div><div class='row whats-new-actions'>";
        if (more) html += Button("whats-new-more", "See " + std::to_string(more) + " more change" + (more == 1 ? "" : "s"), "ghost");
    }
    return html + "<div class='grow'></div>" + Button("whats-new-close", "Got it", "primary") + "</div></div></div>";
}

void RmlUiController::CheckPollPrompt() {
    if (!m_state || !m_state->polls) return;
    const auto& live = *m_snap.live;
    if (!m_pollRefreshSequence) m_pollRefreshSequence = live.summarySequence;
    if (live.summarySequence != *m_pollRefreshSequence) {
        m_pollRefreshSequence = live.summarySequence;
        m_state->polls->Refresh();
    }
    if (m_poll) {
        if (m_poll->stage != PollPrompt::Stage::Sending) return;
        auto outcome = m_state->polls->TakeVoteOutcome();
        if (!outcome || outcome->pollId != m_poll->poll.id) return;
        m_poll->stage = outcome->status == PollVoteOutcome::Status::Failed ? PollPrompt::Stage::Failed : PollPrompt::Stage::Done;
        m_poll->outcome = std::move(outcome);
        RebuildPromptRoot();
        if (auto* root = Root("prompt-root")) {
            Rml::ElementList bars;
            root->GetElementsByClassName(bars, "poll-bar-fill");
            for (auto* bar : bars)
                UiMotion::Scale(*bar, 0.015f, 1.f, 0.22f);
        }
        m_renderDirty = true;
        return;
    }
    // Shown only on the open dashboard between matches, and never over another prompt.
    if (!m_state->ui.showMenu || m_promptsDeferred || !m_config.onboarding_completed || m_onboarding.IsVisible() ||
        m_statsApiPrompt != StatsApiPrompt::Hidden || m_sessionExpiredPrompt || m_dejaVuPrompt || m_sharePrompt || m_whatsNew)
        return;
    auto next = m_state->polls->Next();
    if (!next) return;
    m_poll = PollPrompt{std::move(*next)};
    m_pollMarkedSeen = false;
    RebuildPromptRoot();
    m_renderDirty = true;
}

bool RmlUiController::HandlePollAction(const std::string& action, Rml::Element* target) {
    if (!m_poll) return true;
    auto& prompt = *m_poll;
    const bool editable = prompt.stage == PollPrompt::Stage::Asking || prompt.stage == PollPrompt::Stage::Failed;
    if (action == "poll-choice" && editable) {
        PollView::Choose(prompt.poll, prompt.answer, Attribute(target, "data-value"));
    } else if (action == "poll-scale" && editable) {
        const int value = std::atoi(Attribute(target, "data-value").c_str());
        if (value >= 1 && value <= 5) prompt.answer.scale = value;
    } else if (action == "poll-vote" && editable) {
        if (!PollView::AnswerReady(prompt.poll, prompt.answer) || !m_state || !m_state->polls) return true;
        prompt.stage = PollPrompt::Stage::Sending;
        m_state->polls->Vote(prompt.poll.id, prompt.answer);
    } else if ((action == "poll-skip" || action == "poll-close") && prompt.stage != PollPrompt::Stage::Sending) {
        m_poll.reset();
    } else {
        return true;
    }
    RebuildPromptRoot();
    m_renderDirty = true;
    return true;
}

void RmlUiController::CheckAccountLinkPrompt() {
    if (!m_config.onboarding_completed || m_config.account_link_prompt_shown) {
        m_accountPromptPending = false;
        return;
    }
    const AccountStatusSnapshot accountStatus = m_accountClient ? m_accountClient->GetStatus() : AccountStatusSnapshot{};
    if (m_promptsDeferred || accountStatus.state == AccountAuthState::Migrating) {
        m_accountPromptPending = true;
        return;
    }
    m_accountPromptPending = false;
    if (accountStatus.state == AccountAuthState::SignedIn || (m_accountClient && m_accountClient->IsSignedIn()) ||
        !m_config.account_refresh_token.empty()) {
        return;
    }
    m_settingsPage = SettingsPage::Accounts;
    m_settingsSearch.clear();
    if (m_state) {
        m_accountOfferOpenedMenu = !m_state->ui.showMenu;
        m_state->ui.showMenu = true;
    }
    RebuildSettings();
    Config::Update([](ConfigData& c) { c.account_link_prompt_shown = true; });
    m_config = Config::Read();
    m_renderDirty = true;
}

bool RmlUiController::HandlePromptsAction(const std::string& action, Rml::Element* target) {
    if (action == "statsapi-prompt-path") {
        auto* path = Root("prompt-full-path");
        if (!path || !m_state) return true;
        const bool reveal = !path->HasChildNodes();
        std::string text;
        if (reveal) {
            std::lock_guard lock(m_state->status->statsApiMutex);
            text = m_state->status->statsApiResult.path;
        }
        SetElementRml(path, Escape(text));
        SetElementText(target, reveal ? "Hide path" : "Show full path");
        return true;
    } else if (action == "statsapi-prompt-fix") {
        if (CheckStatsApi(StatsApiAction::Setup, false)) SetStatsApiPrompt(StatsApiPrompt::Repairing);
        return true;
    } else if (action == "statsapi-prompt-close") {
        SetStatsApiPrompt(StatsApiPrompt::Hidden);
        return true;
    } else if (action == "statsapi-prompt-troubleshoot") {
        SetStatsApiPrompt(StatsApiPrompt::Hidden);
        m_settingsPage = SettingsPage::Troubleshooting;
        m_settingsSearch.clear();
        if (m_state) m_state->ui.showMenu = true;
        m_renderDirty = true;
        return true;
    } else if (action.starts_with("whats-new-")) {
        m_whatsNew = action != "whats-new-close";
        // a closing window keeps its page while it fades
        if (m_whatsNew) m_whatsNewMore = action == "whats-new-more";
        RebuildPromptRoot();
        m_renderDirty = true;
        return true;
    } else if (action == "session-prompt-close") {
        m_sessionExpiredPrompt = false;
        RebuildPromptRoot();
        m_renderDirty = true;
        return true;
    } else if (action == "session-sign-in") {
        m_sessionExpiredPrompt = false;
        RebuildPromptRoot();
        m_settingsPage = SettingsPage::Accounts;
        m_settingsSearch.clear();
        if (m_state) {
            m_state->ui.showMenu = true;
            m_state->ui.dashboardLayoutEditMode = false;
        }
        if (m_accountClient) m_accountClient->BeginSignInAsync(true);
        RebuildSettings();
        m_renderDirty = true;
        return true;
    } else if (action == "open-rank-settings") {
        if (m_accounts.IsVisible()) HideAccounts();
        m_settingsPage = SettingsPage::Accounts;
        m_settingsSearch.clear();
        if (m_state) m_state->ui.showMenu = true;
        m_renderDirty = true;
        return true;
    } else if (action == "dejavu-prompt-import") {
        if (m_dbManager) {
            const bool started = StartBackgroundTask(
                "Importing DejaVu history...",
                [this, db = m_dbManager, path = m_dejaVuPath, account = m_dejaVuAccount](std::stop_token) -> std::function<void()> {
                    const auto result = db->ImportDejaVuHistory(std::filesystem::path(path), account);
                    return [this, result] {
                        if (result.imported) {
                            ShowToast("Imported DejaVu records for " + GroupThousands(result.players) + " players.");
                        } else {
                            ShowToast("DejaVu import failed: " + result.error, Toast::Error);
                        }
                    };
                });
            if (!started) return true;
        }
        m_dejaVuPrompt = false;
        RebuildPromptRoot();
        m_renderDirty = true;
        return true;
    } else if (action == "share-prompt-accept" || action == "share-prompt-decline") {
        AnswerSharePrompt(action == "share-prompt-accept");
        return true;
    } else if (action == "dejavu-prompt-decline" || action == "dejavu-prompt-later") {
        if (action == "dejavu-prompt-decline" && m_dbManager) m_dbManager->AsyncDeclineDejaVuImport();
        m_dejaVuPrompt = false;
        RebuildPromptRoot();
        m_renderDirty = true;
        return true;
    } else {
        return false;
    }
    return true;
}
