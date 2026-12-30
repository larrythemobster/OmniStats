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
#include "network/api/ReplayUploader.hpp"
#include <ctime>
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
            if (localtime_s(&local, &t) == 0) std::strftime(date, sizeof date, "%d %b %Y", &local);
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
                << "</div><div class='row gap-xs'>"
                << "<button class='ghost' data-action='account-manage-devices'>Manage devices</button>"
                << "<button class='ghost' data-action='account-sign-out'>Sign out</button>"
                << "</div></div>";
            if (accountStatus.clockSkew) {
                out << "<div class='setting-help loss'>" << Escape(kAccountClockSkewMessage) << "</div>";
            }
            out << ToggleControl("custom_api_enabled", "Use OmniStats ranks", "Look up lobby ranks with your OmniStats account.",
                                 config.custom_api_enabled);
        } else if (accountStatus.state == AccountAuthState::Migrating) {
            out << "<div class='setting-help'>Linking this PC with your saved account credentials...</div>";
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
                << "<div class='setting-name'>Player ranks and MMR</div>"
                << "<div class='setting-help'>Use your OmniStats account, not your Epic Games or Rocket League login. Signing in does not upload your match history.</div>";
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
    out << SectionStart("Other integrations") << "<div class='integration-options'>"
        << ActionRow("Camera presets",
                     "On each account, open Rocket League to the main menu, then quit. Export before switching accounts. Import afterward, then restart the game. Import backs up your settings and changes only the camera, not your controls.",
                     Button("camera-preset-export", "Export", "ghost") + Button("camera-preset-import", "Import", "ghost"))
#if OMNISTATS_ENABLE_DISCORD
        << ToggleControl("discord_rpc_enabled", "Discord Rich Presence",
                         "Show your match on Discord. Ages 13+ only, or older if Discord requires it in your country. Restart OmniStats to apply.",
                         config.discord_rpc_enabled)
#endif
        << "</div>" << SectionEnd();
    return out.str();
}

std::string SettingsPages::RenderReplays(
    const ConfigData& config, const std::string& pendingToken, bool showToken,
    const std::shared_ptr<UiState>& state, BindCaptureTarget bindCaptureTarget, const std::set<std::string>& openGroups) {
    std::ostringstream out;
    out << SectionStart("On this PC")
        << ToggleControl("analyze_saved_replays", "Analyze saved replays",
                         "Read existing and new replays for boost pickups and positioning. No uploads or automatic key presses required.",
                         config.analyze_saved_replays)
        << ToggleControl("auto_save_replays", "Auto-save replays",
                         "OmniStats presses your save-replay key while Rocket League is in focus. Nothing is injected into the game.", config.auto_save_replays);
    if (config.auto_save_replays) {
        const bool active = bindCaptureTarget == BindCaptureTarget::KeySaveReplay;
        const std::string bindTarget = std::to_string(static_cast<int>(BindCaptureTarget::KeySaveReplay));
        out << "<div class='setting-row'><div class='setting-info'><div class='setting-name'>Save replay key</div>"
            << "<div class='setting-help'>Use the same key as Save Replay in Rocket League.</div></div><div class='row gap-xs'>"
            << "<button data-action='capture-bind' data-bind='" << bindTarget << "'>"
            << (active ? "Press a key..." : Escape(GetKeyDisplayName(config.key_save_replay))) << "</button>"
            << "<button class='ghost' data-action='" << (active ? "cancel-bind" : "clear-bind")
            << "' data-bind='" << bindTarget << "'>" << (active ? "Cancel" : "Clear") << "</button></div></div>";
        if (active && state && !state->ui.shortcutError.empty()) {
            out << "<div class='setting-help loss'>" << Escape(state->ui.shortcutError) << "</div>";
        } else if (!active && !IsValidSaveReplayKey(config.key_save_replay)) {
            out << "<div class='setting-help loss'>Set your save-replay key to start saving replays.</div>";
        } else if (!active && state && state->status->replaySaveMissedKey.load() == config.key_save_replay) {
            out << "<div class='setting-help loss'>Rocket League didn't save your last replay. Check that Save Replay in its controls uses this key.</div>";
        }
    }
    out << SectionEnd();

    const bool uploading = config.auto_upload_replays && config.ballchasing_upload_notice_accepted;
    const bool optionsOpen = openGroups.contains("uploads");
    const bool consent = Config::HasCurrentConsent(config);
    const bool rejected = state && state->status->ballchasingTokenRejected.load();
    const bool validToken = uploading && consent && !rejected && !ReplayDestinationFingerprint(config.ballchasing_token).empty();
    out << SectionStart("Ballchasing uploads")
        << ToggleControl("auto_upload_replays", "Auto-upload new replays", "Send new replay files to your Ballchasing account.", uploading);

    const char* matches = config.ballchasing_filter_ranked_only
                              ? (config.ballchasing_filter_wins_only ? "Ranked wins only" : "Ranked matches only")
                              : (config.ballchasing_filter_wins_only ? "Wins only" : "All matches");
    out << ActionRow("API token, visibility and filters", "Visibility: " + config.ballchasing_visibility + " · " + matches,
                     Button("settings-group:uploads", optionsOpen ? "Hide settings" : "Upload settings", "ghost"));
    if (optionsOpen) {
        const auto& token = pendingToken.empty() ? config.ballchasing_token : pendingToken;
        out << "<div class='fold-options' id='options-uploads'>" << ActionRow("API token", "Get a token from ballchasing.com.", std::string("<input type='") + (showToken ? "text" : "password") + "' class='text' data-setting='ballchasing_token' value='" + Escape(token) + "'/>" + Button("toggle-token", showToken ? "Hide" : "Show", "ghost"))
            << SelectRow("ballchasing_visibility", "Upload visibility", "", {{"private", "Private"}, {"unlisted", "Unlisted"}, {"public", "Public"}}, config.ballchasing_visibility)
            << "<div class='setting-help'>Filters wait for a verified match in your history.</div>"
            << ToggleControl("ballchasing_filter_ranked_only", "Ranked matches only", "", config.ballchasing_filter_ranked_only)
            << ToggleControl("ballchasing_filter_wins_only", "Wins only", "", config.ballchasing_filter_wins_only) << "</div>";
    }

    if (config.auto_upload_replays && !config.ballchasing_upload_notice_accepted) {
        out << "<div class='setting-help loss'>Uploads are paused. Turn on auto-upload to review the replay privacy notice.</div>";
    } else if (uploading && !consent) {
        out << "<div class='setting-help loss'>Review the current terms and privacy policy before uploading.</div>";
    } else if (uploading && rejected) {
        out << "<div class='setting-help loss'>Ballchasing rejected this token. Enter a new one in Upload settings.</div>";
    } else if (uploading && !validToken) {
        out << "<div class='setting-help loss'>Enter a valid API token in Upload settings to start uploading.</div>";
    }

    if (state) {
        ReplayUploadStatus status;
        {
            std::lock_guard lock(state->status->replayUploadMutex);
            status = state->status->replayUploadStatus;
        }
        if (status.uploadedToday > 0 || status.retrying > 0 || status.failed > 0 || status.review > 0 || status.retryAt > 0) {
            out << "<div class='setting-row'><div class='setting-info'>"
                << "<div class='setting-name'>Upload queue</div>"
                << "<div class='setting-help'>" << status.uploadedToday << " uploaded today · "
                << status.retrying << " retrying · " << status.failed << " failed";
            if (status.review > 0) out << " · " << status.review << " awaiting review";
            out << "</div>";
            if (status.retryAt > 0) {
                const auto time = static_cast<std::time_t>(status.retryAt);
                std::tm local{};
                char date[48]{};
                out << "<div class='setting-help'>" << Escape(status.retryReason) << ". ";
                if (localtime_s(&local, &time) == 0 && std::strftime(date, sizeof date, "%d %b %Y at %H:%M:%S", &local))
                    out << "Next retry no earlier than " << Escape(date) << " local time.";
                else
                    out << "Uploads will wait for Ballchasing's limit to reset.";
                out << "</div>";
            }
            out << "</div>";
            if (status.failed > 0) out << Button("retry-failed-uploads", "Retry failed", "ghost");
            out << "</div>";
        }
        if (status.review > 0 && status.reviewId > 0) {
            const bool known = status.reviewVisibility == "private" || status.reviewVisibility == "unlisted" || status.reviewVisibility == "public";
            out << "<div class='setting-row' id='replay-review-" << status.reviewId << "'><div class='setting-info'>"
                << "<div class='setting-name' style='overflow-wrap:break-word'>Review " << Escape(status.reviewFileName) << "</div>"
                << "<div class='setting-help'>Original visibility: " << (known ? status.reviewVisibility : "unknown")
                << ". The account or audience changed, or the original settings are missing.</div>"
                << "<div class='setting-help'>Discarding removes only this upload. The replay stays on your PC.</div>";
            if (!uploading) out << "<div class='setting-help'>Turn on auto-upload to send this replay privately.</div>";
            out << "<div class='row wrap gap-sm' style='margin-top:8dp'>";
            if (validToken && (pendingToken.empty() || pendingToken == config.ballchasing_token)) {
                out << "<button class='primary' data-action='replay-review-private' data-review-id='" << status.reviewId
                    << "' data-config-revision='" << Config::Revision() << "'>Upload privately to current account</button>";
            }
            out << "<button class='ghost' data-action='replay-review-discard' data-review-id='" << status.reviewId
                << "'>Discard upload</button></div></div></div>";
        }
    }
    out << SectionEnd();
    return out.str();
}
