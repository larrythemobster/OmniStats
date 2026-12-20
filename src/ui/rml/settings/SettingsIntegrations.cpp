#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include "ui/rml/settings/SettingsPages.hpp"
#include <commdlg.h>

#include "core/config/AppVersion.hpp"
#include "utils/Storage.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "database/DatabaseManager.hpp"
#include "ui/UiState.hpp"
#include "core/pro/EntitlementService.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include <memory>
#include <mutex>
#include <string>
#include "network/api/AccountClient.hpp"
#include "network/omninet/OmniNet.hpp"
#include "platform/KeyPressSimulator.hpp"
#include "ui/Formatting.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/backend/RmlInputWin32.hpp"
#include "ui/rml/widgets/RmlMmrGraphLines.hpp"

#include "ui/rml/controller/RmlUiHelpers.hpp"

using namespace RmlUiDetail;

std::string SettingsPages::RenderPro(const EntitlementSnapshot& pro, bool signedIn) {
    if (signedIn && (pro.state == EntitlementSnapshot::State::Error || pro.state == EntitlementSnapshot::State::Unknown)) {
        const bool failed = pro.state == EntitlementSnapshot::State::Error;
        return SectionStart("OmniStats Pro") +
               ActionRow(failed ? "Couldn't verify Pro" : "Checking Pro status...",
                         failed ? "OmniStats will retry automatically. You don't need to buy another plan." : "Waiting for your account status.",
                         Button("pro-refresh", "Refresh Pro status", "ghost")) +
               SectionEnd();
    }
    if (!pro.IsPro() && !pro.offerEnabled) return {};
    std::ostringstream out;
    out << SectionStart("OmniStats Pro");
    if (pro.IsPro()) {
        std::string plan = pro.source == "beta" ? "Open beta" : pro.status == "trialing" ? "Free trial"
                                                                                         : "Active";
        std::string help;
        if (pro.expiresAtUnix) {
            const std::time_t t = static_cast<std::time_t>(*pro.expiresAtUnix);
            std::tm local{};
            char date[32]{};
            if (localtime_s(&local, &t) == 0) std::strftime(date, sizeof date, "%b %d, %Y", &local);
            help = std::string(pro.cancelAtPeriodEnd || pro.plan == "gift" || pro.plan == "referral" ? "Ends " : "Renews ") + date + ".";
        } else if (pro.plan == "lifetime") {
            help = "Lifetime access.";
        }
        out << "<div class='setting-row'><div class='setting-info'><div class='setting-name win'>" << Escape(plan)
            << " <span class='pro-badge'>PRO</span></div><div class='setting-help'>"
            << Escape(help + (help.empty() ? "" : " ") + "Coach reports, long-range trends and duo reports are in Insights.")
            << "</div></div><div class='row gap-sm setting-actions'>" << Button("pro-refresh", "Refresh Pro status", "ghost")
            << Button("pro-open-pricing", "Manage", "ghost") << "</div></div>";
    } else if (!signedIn) {
        out << ActionRow("Signed out", "Sign in above to check your Pro access.",
                         Button("pro-open-pricing", "See plans", "ghost"));
    } else {
        out << ActionRow("Not active", "See available plans and check whether your account qualifies for a free trial.",
                         Button("pro-refresh", "Refresh Pro status", "ghost") + Button("pro-open-pricing", "See plans", "primary"));
    }
    out << ActionRow("Long-range trends", "Compare weeks and seasons by playlist.",
                     Button("pro-open-trends", pro.IsPro() ? "Open trends" : "Preview trends", "ghost"));
    out << SectionEnd();
    return out.str();
}

std::string SettingsPages::RenderAccounts(
    const ConfigData& config, const AccountStatusSnapshot& accountStatus, bool showFallback, bool pro) {
    std::ostringstream out;
    const bool signedIn = accountStatus.state == AccountAuthState::SignedIn;
    out << SectionStart("Live ranks");
    if (OmniNet::Available()) {
        if (signedIn) {
            out << "<div class='setting-row'><div class='setting-info'>"
                << "<div class='setting-name win'>Connected as " << Escape(accountStatus.displayName)
                << (pro ? " <span class='pro-badge'>PRO</span>" : "") << "</div>"
                << "<div class='setting-help'>"
                << (config.custom_api_enabled ? "Lobby ranks come from your OmniStats account."
                                              : "OmniStats ranks are turned off for this PC.")
                << "</div></div><div class='row gap-xs'>"
                << "<button class='ghost' data-action='account-manage-devices'>Manage devices</button>"
                << "<button class='ghost' data-action='account-sign-out'>Sign out</button>"
                << "</div></div>";
            if (accountStatus.clockSkew) {
                out << "<div class='setting-help loss'>" << Escape(kAccountClockSkewMessage) << "</div>";
            }
            out << ToggleControl("custom_api_enabled", "Use OmniStats ranks", "Look up lobby ranks with your OmniStats account.",
                                 config.custom_api_enabled);
        } else if (accountStatus.state == AccountAuthState::Migrating) {
            out << "<div class='setting-row'><div class='setting-info'>"
                << "<div class='setting-name'>Upgrading account connection...</div>"
                << "<div class='setting-help'>Linking this PC using your saved account credentials.</div>"
                << "</div><div class='row gap-xs'>"
                << "<button class='ghost' disabled='disabled'>Connecting...</button>"
                << "</div></div>";
        } else if (accountStatus.state == AccountAuthState::AwaitingApproval) {
            out << "<div class='setting-row'><div class='setting-info'>"
                << "<div class='setting-name'>Finish connecting in your browser</div>"
                << "<div class='setting-help'>Sign in or create an account, then approve this PC. This page updates automatically.</div>"
                << "</div><div class='row gap-xs'>"
                << "<button class='primary' data-action='account-open-verify'>Open browser again</button>"
                << "<button class='ghost' data-action='account-cancel'>Cancel</button>"
                << "</div></div>"
                << "<button class='ghost compact' data-action='account-toggle-fallback'>Browser didn't open?</button>";
            if (showFallback) {
                out << "<div class='account-code-card'>"
                    << "<div class='setting-help'>Open the sign-in link and match this code in your browser. Discord signup uses a separate code.</div>"
                    << "<div class='label'>PC approval code</div>"
                    << "<div class='account-user-code mono'>" << Escape(accountStatus.userCode) << "</div>"
                    << "<div class='row gap-xs center' style='margin-top:8dp'>"
                    << "<button class='primary compact' data-action='account-copy-link'>Copy sign-in link</button>"
                    << "</div></div>";
            }
        } else {
            out << "<div class='setting-row'><div class='setting-info'>"
                << "<div class='setting-name'>Connect live ranks</div>"
                << "<div class='setting-help'>Sign in to OmniStats to see player ranks and MMR. Your match history stays on this PC.</div>"
                << "<div class='setting-help'>Use an OmniStats account, not your Epic Games or Rocket League login.</div>";
            if (accountStatus.clockSkew) {
                out << "<div class='setting-help loss'>" << Escape(kAccountClockSkewMessage) << "</div>";
            } else if (accountStatus.state == AccountAuthState::Error && !accountStatus.errorMessage.empty()) {
                out << "<div class='setting-help loss'>" << Escape(accountStatus.errorMessage) << "</div>";
            }
            out << "</div><div class='row gap-xs'>"
                << "<button class='primary' data-action='account-sign-in'>Sign in with OmniStats</button>";
            if (!config.custom_api_key.empty()) {
                out << "<button class='ghost' data-action='account-retry-migration'>Retry migration</button>";
            }
            out << "</div></div>";
        }
    }
    const bool omniRanks = OmniNet::Available() && signedIn && config.custom_api_enabled;
    out << ToggleControl("enable_mmr_tracking", "Tracker Network rank lookup",
                         omniRanks ? "Fills in players OmniStats can't find. Sends lobby player names and platform IDs to Tracker Network."
                                   : "Sends lobby player names and platform IDs to Tracker Network to look up public ranks.",
                         config.enable_mmr_tracking);
    out << SectionEnd();
    out << SectionStart("Camera presets")
        << "<div class='setting-help section-help'>Launch the intended Rocket League account to the main menu, then quit the game. Export before switching accounts; import after switching. Import creates a backup before updating, and changes take effect when you relaunch Rocket League.</div>"
        << ActionRow("Rocket League camera settings", "Only camera settings are transferred, not controls.",
                     Button("camera-preset-export", "Export", "ghost") + Button("camera-preset-import", "Import", "ghost"))
        << SectionEnd();
    out << SectionStart("Discord")
        << ToggleControl("discord_rpc_enabled", "Discord Rich Presence", "Shows your current match on your Discord profile. Takes effect after you restart OmniStats.", config.discord_rpc_enabled)
        << SectionEnd();
    return out.str();
}

std::string SettingsPages::RenderReplays(
    const ConfigData& config, const std::string& pendingToken, bool showToken,
    const std::shared_ptr<UiState>& state, BindCaptureTarget bindCaptureTarget) {
    const std::string tokenToUse = pendingToken.empty() && !config.ballchasing_token.empty() ? config.ballchasing_token : pendingToken;
    std::ostringstream out;
    out << SectionStart("Local analysis")
        << ToggleControl("analyze_saved_replays", "Analyze saved replays",
                         "Read existing and new Rocket League replays on this PC to add boost pickups and positioning to tracked matches. No uploads or automatic key presses required.",
                         config.analyze_saved_replays)
        << SectionEnd();
    out << SectionStart("Ballchasing uploads")
        << "<div class='setting-help section-help'>Upload saved replay files to your Ballchasing account. Get an API token from ballchasing.com.</div>"
        << "<div class='setting-row'><div class='setting-info'><div class='setting-name'>API token</div></div><div class='row gap-sm'><input type='" << (showToken ? "text" : "password") << "' class='text' data-setting='ballchasing_token' value='" << Escape(tokenToUse) << "'/><button class='ghost' data-action='toggle-token'>" << (showToken ? "Hide" : "Show") << "</button></div></div>";
    const bool uploading = config.auto_upload_replays && config.ballchasing_upload_notice_accepted;
    if (config.auto_upload_replays && !config.ballchasing_upload_notice_accepted) {
        out << "<div class='setting-help loss'>Uploads are paused. Turn on auto-upload to review the replay privacy notice.</div>";
    } else if (uploading && config.ballchasing_token.empty()) {
        out << "<div class='setting-help loss'>Add an API token to start uploading replays.</div>";
    } else if (uploading && state && state->status->ballchasingTokenRejected.load()) {
        out << "<div class='setting-help loss'>Ballchasing rejected this token. Uploads are paused until you enter a valid one.</div>";
    }

    out << ToggleControl("auto_upload_replays", "Auto-upload new replays", "Sends new replays to Ballchasing. Filters wait for a verified match in your history.", uploading);
    if (uploading) {
        out << SelectRow("ballchasing_visibility", "Upload visibility", "", {{"private", "Private"}, {"unlisted", "Unlisted"}, {"public", "Public"}}, config.ballchasing_visibility)
            << ToggleControl("ballchasing_filter_ranked_only", "Ranked matches only", "", config.ballchasing_filter_ranked_only)
            << ToggleControl("ballchasing_filter_wins_only", "Wins only", "", config.ballchasing_filter_wins_only);
    }

    if (state) {
        ReplayUploadStatus status;
        {
            std::lock_guard lock(state->status->replayUploadMutex);
            status = state->status->replayUploadStatus;
        }
        if (config.auto_upload_replays || status.uploadedToday > 0 || status.retrying > 0 || status.failed > 0) {
            out << "<div class='setting-row'><div class='setting-info'>"
                << "<div class='setting-name'>Upload queue</div>"
                << "<div class='setting-help'>" << status.uploadedToday << " uploaded today · "
                << status.retrying << " retrying · "
                << status.failed << " failed</div></div>";
            if (status.failed > 0) {
                out << "<button class='ghost' data-action='retry-failed-uploads'>Retry failed</button>";
            }
            out << "</div>";
        }
    }
    out << SectionEnd();
    out << SectionStart("Replay saving")
        << ToggleControl("auto_save_replays", "Auto-save replays", "Presses your Rocket League save-replay key for you. Nothing is injected into the game.", config.auto_save_replays);
    if (config.auto_save_replays) {
        const bool active = bindCaptureTarget == BindCaptureTarget::KeySaveReplay;
        const std::string bindTarget = std::to_string(static_cast<int>(BindCaptureTarget::KeySaveReplay));
        out << "<div class='setting-row'><div class='setting-info'><div class='setting-name'>Save replay key</div>"
            << "<div class='setting-help'>Matches the Save Replay bind configured in Rocket League.</div></div><div class='row gap-xs'>"
            << "<button data-action='capture-bind' data-bind='" << bindTarget << "'>"
            << (active ? "Press a key..." : Escape(GetKeyDisplayName(config.key_save_replay))) << "</button>"
            << "<button class='ghost' data-action='" << (active ? "cancel-bind" : "clear-bind")
            << "' data-bind='" << bindTarget << "'>" << (active ? "Cancel" : "Clear") << "</button></div></div>";
        if (!active && !IsValidSaveReplayKey(config.key_save_replay)) {
            out << "<div class='setting-help loss'>Set your save-replay key to start saving replays.</div>";
        }
    }
    out << SectionEnd();
    return out.str();
}
