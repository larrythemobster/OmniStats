#include "ui/rml/RmlUiPch.hpp"
#include "core/session/SessionCore.hpp"
#include "network/api/AccountClient.hpp"
#include <windows.h>
#include <shellapi.h>
#include "ui/config/LayoutPresets.hpp"
#include "ui/config/WidgetSettings.hpp"
#include "core/tournaments/TournamentSchedule.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include <shobjidl.h>
#include <commdlg.h>

#include "core/config/AppVersion.hpp"
#include "core/game/RocketLeagueCameraPresets.hpp"
#include "utils/Storage.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "utils/SupportBundle.hpp"
#include "network/streaming/StreamingServer.hpp"
#include "ui/streaming/StreamingUrls.hpp"
#include "database/DatabaseManager.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include <bit>
#include <functional>
#include <string>
#include <string_view>
#include "network/api/RemoteConfig.hpp"
#include "network/api/ReplayUploader.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#include "ui/Formatting.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/backend/RmlInputWin32.hpp"
#include "ui/rml/widgets/RmlMmrGraphLines.hpp"

#include "ui/rml/controller/RmlUiHelpers.hpp"

using namespace RmlUiDetail;

namespace {
    enum class DashboardFit { Fits,
                              Moved,
                              Folded,
                              TooSmall };

    DashboardFit FitColumns(Rml::Element& content, DashboardLayout::LayoutConfig& layout, int previousGamesLimit) {
        using namespace DashboardLayout;
        const float overflow = content.GetScrollHeight() - content.GetClientHeight();
        if (overflow <= 1.f) return DashboardFit::Fits;
        auto* columns = content.QuerySelector(".dashboard-columns");
        if (columns->GetFirstChild()->GetAbsoluteLeft() == columns->GetLastChild()->GetAbsoluteLeft())
            return DashboardFit::TooSmall;
        const float budget = columns->GetOffsetHeight() - overflow - 2.f;
        Sanitize(layout);
        struct Card {
            WidgetPlacement* placement;
            float height, body;
        };
        std::vector<Card> cards;
        Rml::ElementList visible;
        content.QuerySelectorAll(visible, ".dashboard-column .dashboard-widget");
        cards.reserve(visible.size());
        for (auto* widget : visible) {
            const auto id = WidgetIdFromDomString(Attribute(widget, "data-widget"));
            auto it = std::ranges::find(layout.widgets, id, &WidgetPlacement::id);
            float height = widget->GetBox().GetSize(Rml::BoxArea::Margin).y;
            auto* body = widget->QuerySelector(".live-widget");
            if (id == WidgetId::PreviousGames && body) {
                Rml::ElementList rows;
                body->QuerySelectorAll(rows, ".match-data");
                // Rows added to fill spare space will be measured again in the new column.
                const int extra = static_cast<int>(rows.size()) - std::max(10, previousGamesLimit);
                if (extra > 0) height -= static_cast<float>(extra) * (rows[1]->GetAbsoluteTop() - rows[0]->GetAbsoluteTop());
            }
            cards.push_back({&*it, height, body ? body->GetOffsetHeight() : 0.f});
        }

        // At most ten cards. Prefer the fewest moves and keep the order within each column.
        constexpr WidgetId foldOrder[]{WidgetId::LobbyRanks, WidgetId::GamemodeBreakdown, WidgetId::DemoTracker, WidgetId::StreaksStats};
        const unsigned combinations = 1u << cards.size();
        for (size_t folded = 0;; ++folded) {
            unsigned best = combinations;
            int fewest = static_cast<int>(cards.size()) + 1;
            float peak = budget;
            for (unsigned mask = 0; mask < combinations; ++mask) {
                const int moves = std::popcount(mask);
                if (moves > fewest) continue;
                float left = 0.f, right = 0.f;
                for (size_t i = 0; i < cards.size(); ++i) {
                    const auto& card = cards[i];
                    const bool onLeft = card.placement->zone == Zone::Left;
                    const bool move = (mask & (1u << i)) != 0;
                    (onLeft != move ? left : right) += card.height;
                }
                const float tallest = std::max(left, right);
                if (tallest > budget || (moves == fewest && tallest >= peak)) continue;
                best = mask;
                fewest = moves;
                peak = tallest;
            }
            if (best != combinations) {
                for (size_t i = 0; i < cards.size(); ++i) {
                    if (!(best & (1u << i))) continue;
                    auto& card = *cards[i].placement;
                    card.zone = card.zone == Zone::Left ? Zone::Right : Zone::Left;
                    card.order += static_cast<int>(layout.widgets.size());
                }
                Sanitize(layout);
                return folded ? DashboardFit::Folded : DashboardFit::Moved;
            }
            if (folded == std::size(foldOrder)) return DashboardFit::TooSmall;
            for (auto& card : cards) {
                if (card.placement->id == foldOrder[folded] && !card.placement->collapsed) {
                    card.height -= card.body;
                    card.placement->collapsed = true;
                }
            }
        }
    }

    void SelectGraphPlaylist(UiState& state, ConfigData& config, const std::string& playlist) {
        state.ui.SelectGraphCategory(StringToMmrCategory(playlist), state.liveMatch->GetSnapshot()->activeMatchGeneration);
        if (!config.graph_follow_current_playlist) {
            Config::Update([&](ConfigData& c) { c.graph_mmr_category = playlist; });
            config = Config::Read();
        }
    }

    void ApplyVisibilityControl(OverlayLayout::ContainerConfig::Visibility& vis, std::string_view field, const std::string& value, bool checked) {
        if (field == "mode") {
            vis.mode = OverlayLayout::VisibilityModeFromConfigString(value);
        } else if (field == "event") {
            vis.event = OverlayLayout::VisibilityEventFromConfigString(value);
        } else if (field == "seconds") {
            vis.seconds = std::clamp(std::atoi(value.c_str()), OverlayLayout::kMinVisibilitySeconds, OverlayLayout::kMaxVisibilitySeconds);
        } else if (field == "key_held") {
            vis.alsoWhileKeyHeld = checked;
        } else if (field == "hide_replay") {
            vis.hideDuringReplay = checked;
        }
        OverlayLayout::Sanitize(vis);
    }
}

void RmlUiController::ProcessEvent(Rml::Event& event) {
    if (m_rebuildingUi) return;
    Rml::Element* target = event.GetTargetElement();
    if (!target) return;
    const uint64_t configRevisionBefore = Config::Revision();
    const std::string type = event.GetType().c_str();
    if ((type == "mousedown" || type == "click") && m_sessionRecapDismissAtMs) {
        m_sessionRecapDismissAtMs = SteadyNowMs() + kSessionRecapIdleTimeoutMs;
    }
    if (type == "click" || type == "change" || type == "input" ||
        type == "mouseup" || type == "blur") m_interactionUpdatePending = true;
    if (type == "mousedown") {
        m_pointerPressed = true;
        m_accountOfferOpenedMenu = false;
    }
    if (type == "click")
        HandleClick(target);
    else if (type == "change")
        HandleChange(target, event);
    else if (type == "input")
        HandleInput(target);
    else if (type == "blur") {
        const std::string key = Attribute(target, "data-setting");
        if (key == "statsapi_path") {
            HandleChange(target, event);
        } else {
            std::string_view colorKey;
            char component = 0;
            if (ParseThemeComponentKey(key, colorKey, component)) m_themeEditor.CommitColorPick();
        }
    } else if (type == "mousedown")
        m_layoutDrag.HandleMouseDown(target, event);
    else if (type == "mousemove") {
        if (m_insights.IsVisible() && m_insights.model.CurrentTab() == InsightsView::Tab::Recap) {
            const int game = target->IsClassSet("recap-point-hit") ? target->GetAttribute("data-game", -1) : -1;
            m_renderDirty |= m_insights.model.Review().Hover(game);
        }
        m_layoutDrag.HandleMouseMove(event);
    } else if (type == "mouseup")
        m_layoutDrag.HandleMouseUp(event);

    const uint64_t configRevisionAfter = Config::Revision();
    if (configRevisionAfter != configRevisionBefore) m_lastLocalConfigRevision = configRevisionAfter;
}

void RmlUiController::CopyText(const std::string& text, const char* success, Rml::Element* target) {
    if (text.empty() || !m_systemInterface.TrySetClipboardText(text)) {
        ShowToast("Couldn't copy to the clipboard. Try again.", Toast::Error);
        return;
    }
    if (target) m_controlMotion.Confirm(target);
    ShowToast(success);
}

bool RmlUiController::ShareLink(const std::string& url) {
    const bool copied = m_systemInterface.TrySetClipboardText(url);
    const bool opened = m_systemInterface.OpenBrowser(url);
    if (opened && copied)
        ShowToast("Browser opened. Link copied.");
    else if (opened)
        ShowToast("Browser opened. Couldn't copy the link. Try again.", Toast::Error);
    else if (copied)
        ShowToast("Couldn't open the browser. Link copied.", Toast::Error);
    else
        ShowToast("Couldn't open the browser or copy the link. Try again.", Toast::Error);
    return opened || copied;
}

void RmlUiController::HandleClick(Rml::Element* target) {
    Rml::Element* actionTarget = target;
    std::string action;
    while (actionTarget && action.empty()) {
        if (actionTarget->IsPseudoClassSet("disabled") || actionTarget->HasAttribute("disabled")) return;
        action = Attribute(actionTarget, "data-action");
        if (action.empty()) actionTarget = actionTarget->GetParentNode();
    }
    if (!actionTarget || action.empty()) return;
    target = actionTarget;
    if (action == "toast-undo") {
        UndoToast(target);
        return;
    }
    if (action == "toast-dismiss") {
        DismissToast(target);
        return;
    }
    if (HandleViewAction(action, target)) return;
    if (m_themeEditor.HandleAction(action, target)) return;

    if (action == "preview-select" || action == "preview-hidden") {
        if (action == "preview-select" && m_layoutDrag.m_suppressPreviewClick) return;
        auto* preview = target->Closest(".layout-preview");
        auto* caption = preview->QuerySelector(".layout-caption");
        auto* selected = preview->QuerySelector(".layout-block.selected");
        if (selected) selected->SetClass("selected", false);
        const bool select = action == "preview-select" && selected != target;
        const bool showHidden = action == "preview-hidden" && !caption->IsClassSet("show-hidden");
        caption->SetClass("has-selection", select);
        caption->SetClass("show-hidden", showHidden);
        if (auto* hidden = caption->QuerySelector("[data-action='preview-hidden']")) hidden->SetClass("primary", showHidden);
        auto* selection = caption->QuerySelector(".layout-selection");
        if (select) {
            target->SetClass("selected", true);
            const auto widget = WidgetFromDom(Attribute(target, "data-card"));
            const std::string dom = WidgetDomId(widget);
            auto* stack = target->GetParentNode();
            std::string actions = "<div class='setting-name'>" + Escape(DashboardLayout::GetWidgetDisplayName(widget)) +
                                  "</div><div class='row wrap gap-xs'><button data-action='edit-card' data-card='" + dom + "'>Edit</button>";
            if (!m_config.second_monitor_mode && stack->GetNumChildren() > 1)
                actions += "<button data-action='preview-undock' data-card='" + dom + "'>Undock</button>";
            actions += "<button data-action='preview-hide' data-card='" + dom + "'>Hide</button></div>";
            SetElementRml(selection, actions);
        } else if (selected) {
            SetElementRml(selection, "");
        }
        m_renderDirty = true;
    } else if (action == "preview-undock") {
        const auto widget = WidgetFromDom(Attribute(target, "data-card"));
        auto* selected = target->Closest(".layout-preview")->QuerySelector(".layout-block.selected");
        auto* stack = selected->GetParentNode();
        const auto id = Attribute(stack, "data-container");
        const float x = stack->GetAttribute("data-x", 0.0f);
        const float y = stack->GetAttribute("data-y", 0.0f);
        const float w = stack->GetAttribute("data-width", 0.0f);
        m_layoutMotion.Capture(Root("settings-root"));
        Config::Update([&](ConfigData& c) {
            auto& layout = c.overlay_layout;
            auto source = std::ranges::find(layout.containers, id, &OverlayLayout::ContainerConfig::id);
            if (source == layout.containers.end() || source->widgets.size() < 2) return;
            layout.widgetVisibility.try_emplace(widget, OverlayLayout::GetWidgetVisibility(layout, widget));
            std::erase(source->widgets, widget);
            source->SetPosition(x, y);
            OverlayLayout::ContainerConfig panel;
            panel.id = "container_" + std::to_string(GetTickCount64()) + "_" + std::to_string(static_cast<int>(widget));
            panel.widgets = {widget};
            const auto [width, height] = OverlayContainerSize(panel, m_dpiScale, &c);
            panel.SetPosition(x + w + width <= m_width ? x + w : std::max(0.0f, x - width),
                              std::min(y, std::max(0.0f, m_height - height)));
            panel.alignBottom = source->alignBottom;
            layout.containers.push_back(std::move(panel));
        });
        m_config = Config::Read();
        RebuildVisibleUi(false, true);
    } else if (action == "preview-hide" || action == "preview-restore") {
        SetCardEnabled(WidgetFromDom(Attribute(target, "data-card")), action == "preview-restore");
    } else if (action == "toggle-card-details" || action == "toggle-advanced-appearance") {
        bool expanded = false;
        if (action == "toggle-card-details") expanded = m_showCardDetails = !m_showCardDetails;
        if (action == "toggle-advanced-appearance") {
            expanded = m_showAdvancedAppearance = !m_showAdvancedAppearance;
            m_themeEditor.m_deleteTheme.reset();
            if (!expanded) m_controlMotion.Fold(Root("settings-root"), "advanced-appearance");
        }
        RebuildSettings();
        if (action == "toggle-card-details")
            m_controlMotion.Unfold(Root("settings-root"), expanded ? "card-details" : "card-layout");
        if (expanded && action != "toggle-card-details") {
            if (auto* root = Root("settings-root")) {
                const std::string selector = "[data-action='" + action + "']";
                if (auto* button = root->QuerySelector(selector)) {
                    if (auto* disclosure = button->GetParentNode()) disclosure->ScrollIntoView(true);
                    m_controlMotion.Unfold(root, "advanced-appearance");
                }
            }
        }
    } else if (action == "position-widget" || action == "overlay-edit-toggle" || action == "finish-position") {
        if (m_state) {
            const bool editing = action != "finish-position";
            m_state->ui.dashboardLayoutEditMode = editing;
            m_state->ui.showMenu = false;
            if (!editing) Config::RequestSave();
        }
        SetRootRml("settings-root", "");
        Config::Update([](ConfigData& c) { c.overlay_layout.toolboxOpen = false; });
        m_config = Config::Read();
        RebuildVisibleUi(true, true);
    } else if (action == "overlay-add-widget") {
        const auto widget = WidgetFromDom(Attribute(target, "data-widget"));
        if (LayoutPresets::HidesWidget(m_config, widget, false)) return;
        const float screenWidth = static_cast<float>(m_width);
        const float screenHeight = static_cast<float>(m_height);
        const auto [defaultWidth, defaultHeight] = OverlayWidgetDefaultSize(widget, m_dpiScale);
        Config::Update([=](ConfigData& c) {
            bool alreadyPresent = false;
            for (const auto& container : c.overlay_layout.containers) {
                if (std::find(container.widgets.begin(), container.widgets.end(), widget) != container.widgets.end()) {
                    alreadyPresent = true;
                    break;
                }
            }
            if (alreadyPresent) return;
            OverlayLayout::ContainerConfig container;
            container.id = "container_" + std::to_string(GetTickCount64()) + "_" + std::to_string(static_cast<int>(widget));
            container.x = std::max(12.0f * SanitizedScale(m_dpiScale), screenWidth * 0.5f - defaultWidth * 0.5f);
            container.y = std::max(12.0f * SanitizedScale(m_dpiScale), screenHeight * 0.5f - defaultHeight * 0.5f);
            container.w = defaultWidth;
            container.h = defaultHeight;
            container.widgets = {widget};
            c.overlay_layout.containers.push_back(std::move(container));
            WidgetSettings::SetEnabled(c, widget, false, true, screenWidth, screenHeight);
            OverlayLayout::Sanitize(c.overlay_layout);
        });
        m_config = Config::Read();
        RebuildOverlay();
    } else if (action == "overlay-remove-widget") {
        const auto widget = WidgetFromDom(Attribute(target, "data-widget"));
        const std::string sourceId = Attribute(target, "data-container");
        Config::Update([&](ConfigData& c) {
            for (auto it = c.overlay_layout.containers.begin(); it != c.overlay_layout.containers.end(); ++it) {
                if (it->id != sourceId) continue;
                it->widgets.erase(std::remove(it->widgets.begin(), it->widgets.end(), widget), it->widgets.end());
                if (it->widgets.empty()) c.overlay_layout.containers.erase(it);
                break;
            }
            OverlayLayout::Sanitize(c.overlay_layout);
        });
        m_config = Config::Read();
        RebuildOverlay();
    } else if (action == "overlay-remove-container") {
        const std::string sourceId = Attribute(target, "data-container");
        Config::Update([&](ConfigData& c) {
            c.overlay_layout.containers.erase(
                std::remove_if(c.overlay_layout.containers.begin(), c.overlay_layout.containers.end(),
                               [&](const auto& container) { return container.id == sourceId; }),
                c.overlay_layout.containers.end());
            OverlayLayout::Sanitize(c.overlay_layout);
        },
                       true);
        m_config = Config::Read();
        RebuildOverlay();
    } else if (action == "logo") {
        ClickLogo();
    } else if (action == "window-minimize") {
        if (m_hwnd) ShowWindow(m_hwnd, SW_MINIMIZE);
    } else if (action == "window-maximize") {
        if (m_hwnd) ShowWindow(m_hwnd, IsZoomed(m_hwnd) ? SW_RESTORE : SW_MAXIMIZE);
    } else if (action == "window-close") {
        if (m_hwnd) PostMessageW(m_hwnd, WM_CLOSE, 0, 0);
    } else if (action == "settings-reset-page") {
        const auto page = m_settingsPage;
        if (page != SettingsPage::Statistics && page != SettingsPage::Formatting && page != SettingsPage::Reminders) return;
        const auto copyPage = [this, page](const ConfigData& defaults) {
            Config::Update([&](ConfigData& c) {
                if (page == SettingsPage::Statistics) {
                    c.reset_session_on_close = defaults.reset_session_on_close;
                    c.show_session_recap_on_close = defaults.show_session_recap_on_close;
                    c.show_session_record = defaults.show_session_record;
                    c.show_session_goals = defaults.show_session_goals;
                    c.show_session_saves = defaults.show_session_saves;
                    c.show_session_demos = defaults.show_session_demos;
                    c.show_session_boost = defaults.show_session_boost;
                    c.show_session_assists = defaults.show_session_assists;
                    c.show_session_goal_participation = defaults.show_session_goal_participation;
                    c.show_session_mmr_change = defaults.show_session_mmr_change;
                    c.use_rank_icons = defaults.use_rank_icons;
                    c.show_account_wins_overlay = defaults.show_account_wins_overlay;
                    c.show_player_streaks = defaults.show_player_streaks;
                    for (const auto& mode : PlaylistMetadata::kRatingModes) {
                        if (*mode.lobbySetting) c.LobbyRankColumn(mode.category) = defaults.LobbyRankColumn(mode.category);
                    }
                    c.previous_games_limit = defaults.previous_games_limit;
                    c.show_longest_loss_streak = defaults.show_longest_loss_streak;
                    c.show_gamemode_record_1v1 = defaults.show_gamemode_record_1v1;
                    c.show_gamemode_record_2v2 = defaults.show_gamemode_record_2v2;
                    c.show_gamemode_record_3v3 = defaults.show_gamemode_record_3v3;
                    c.gamemode_breakdown_scope = defaults.gamemode_breakdown_scope;
                } else if (page == SettingsPage::Formatting) {
                    c.imperial_units = defaults.imperial_units;
                    c.crossbar_display_mode = defaults.crossbar_display_mode;
                    c.use_roman_numerals = defaults.use_roman_numerals;
                } else {
                    c.tournament_region = defaults.tournament_region;
                    c.tournament_reminder_minutes = defaults.tournament_reminder_minutes;
                    c.tournament_reminder_standard_only = defaults.tournament_reminder_standard_only;
                    c.tournament_sound_cue = defaults.tournament_sound_cue;
                    c.show_season_countdown = defaults.show_season_countdown;
                    c.season_reminder_days = defaults.season_reminder_days;
                    c.season_reward_reminders = defaults.season_reward_reminders;
                    c.show_season_recap = defaults.show_season_recap;
                    c.group_history_by_season = defaults.group_history_by_season;
                }
            });
            if (page == SettingsPage::Reminders && m_tournamentService) m_tournamentService->RequestRefresh();
            m_config = Config::Read();
            RebuildVisibleUi(true, true);
            ControlMotion::ResetControls(Root("settings-root"));
        };
        auto previous = std::make_shared<const ConfigData>(m_config);
        copyPage(ConfigData{});
        ShowUndoToast("Restored this page's default settings.", [copyPage, previous] { copyPage(*previous); });
    } else if (action == "retry-settings-save") {
        Config::RequestSave();
        RebuildSettings();
    } else if (action == "settings-search-clear") {
        m_settingsSearch.clear();
        RebuildSettings();
        if (auto* search = Root("settings-root")->QuerySelector(".settings-search")) search->Focus();
    } else if (action.starts_with("settings-group:")) {
        const auto group = action.substr(std::string_view("settings-group:").size());
        const bool expanding = !m_openSettingsGroups.erase(group);
        const auto id = "options-" + group;
        if (expanding)
            m_openSettingsGroups.insert(group);
        else if (group != "uploads")
            m_controlMotion.Fold(Root("settings-root"), id);
        if (group == "uploads") m_showBallchasingToken = false;
        RebuildSettings();
        if (expanding) m_controlMotion.Unfold(Root("settings-root"), id);
    } else if (action == "stats-group") {
        m_statGroup = static_cast<SettingsPages::StatGroup>(target->GetAttribute<int>("data-group", 0));
        RebuildSettings();
        if (auto* page = Root("settings-root")->QuerySelector(".settings-page")) page->SetScrollTop(0);
        ControlMotion::ResetControls(Root("settings-root"));
    } else if (action == "settings-page" || action == "settings-more" || action == "edit-card") {
        FinishBindCapture();
        m_themeEditor.m_deleteTheme.reset();
        m_showBallchasingToken = false;
        m_settingsPage = action == "edit-card" ? SettingsPage::Cards : action == "settings-more" ? SettingsPage::More
                                                                                                 : static_cast<SettingsPage>(std::clamp(target->GetAttribute<int>("data-page", 0), 0, static_cast<int>(SettingsPage::Count) - 1));
        if (action == "edit-card") m_showCardDetails = true;
        const bool fromSearch = !m_settingsSearch.empty();
        const char* destination = nullptr;
        std::string shortcutSelector;
        const auto card = Attribute(target, "data-card");
        if (fromSearch) {
            if (m_settingsPage == SettingsPage::Statistics) {
                m_statGroup = static_cast<SettingsPages::StatGroup>(target->GetAttribute<int>("data-group", 0));
                if (m_statGroup == SettingsPages::StatGroup::Session) m_openSettingsGroups.insert("session-fields");
            }
            const auto query = ToLower(m_settingsSearch);
            const auto matches = [&](std::initializer_list<std::string_view> words) {
                return std::any_of(words.begin(), words.end(), [&](auto word) { return query.find(word) != std::string::npos; });
            };
            if (m_settingsPage == SettingsPage::Controls) {
                const auto shortcut = static_cast<BindCaptureTarget>(target->GetAttribute<int>("data-shortcut", 0));
                if (shortcut >= BindCaptureTarget::GamepadOverlay || matches({"controller", "gamepad"})) {
                    m_openSettingsGroups.insert("controller");
                    destination = "#controller-bindings";
                }
                if (shortcut != BindCaptureTarget::None) {
                    shortcutSelector = "[data-action='capture-bind'][data-bind='" + std::to_string(static_cast<int>(shortcut)) + "']";
                    destination = shortcutSelector.c_str();
                }
            }
            if (m_settingsPage == SettingsPage::More) {
                if (matches({"update"}))
                    destination = "[data-setting='enable_auto_updates']";
                else if (matches({"startup", "launch", "windows"}))
                    destination = "[data-setting='run_on_startup']";
                else if (matches({"summary", "post match"}))
                    destination = "[data-setting='show_match_summary']";
                else if (matches({"running", "indicator"}))
                    destination = "[data-setting='show_running_indicator']";
                else if (matches({"focus", "behavior"}))
                    destination = "[data-setting='require_rl_focus']";
            }
            if (m_settingsPage == SettingsPage::Replays && matches({"ballchasing", "upload", "token", "visibility", "public", "private", "unlisted", "filter", "ranked", "wins"})) {
                m_openSettingsGroups.insert("uploads");
                destination = matches({"wins", "ranked", "filter"}) ? "[data-setting='ballchasing_filter_ranked_only']" : "[data-setting='ballchasing_token']";
            }
            if (m_settingsPage == SettingsPage::Streaming) {
                if (matches({"lan", "dual", "second", "pc", "firewall", "network", "port", "key", "server"}))
                    m_openSettingsGroups.insert("obs-server");
                if (matches({"font", "text", "size", "opacity", "style", "title", "vertical", "layout", "color", "colour", "theme", "widget", "playlist", "source", "stats"}))
                    m_openSettingsGroups.insert("obs-design");
                if (matches({"port"}))
                    destination = "[data-setting='streaming_port']";
                else if (matches({"font", "text", "size"}))
                    destination = "[data-setting='streaming_font']";
                else if (matches({"opacity", "color", "colour", "theme"}))
                    destination = "[data-setting='streaming_opacity']";
                else if (matches({"title", "vertical", "layout", "style"}))
                    destination = "[data-setting='streaming_title']";
                else if (matches({"widget", "playlist", "source", "stats"}))
                    destination = "[data-setting='streaming_widget']";
            }
            if (m_settingsPage == SettingsPage::Cards && (!card.empty() || matches({"replay", "visibility", "held"})))
                m_showCardDetails = true;
            if (m_settingsPage == SettingsPage::Appearance && matches({"advanced", "hex", "font", "typography", "import", "export", "copy", "code", "save", "custom", "manage", "load", "reset", "delete"})) {
                m_showAdvancedAppearance = true;
                destination = matches({"font", "typography"}) ? "#appearance-fonts" : matches({"advanced", "hex"}) ? "#theme-colors"
                                                                                                                   : "#theme-management";
            }
            if (m_settingsPage == SettingsPage::Accounts && matches({"camera", "preset"})) destination = "[data-action='camera-preset-import']";
        }
        m_settingsSearch.clear();
        m_searchSelection = -1;
        RebuildSettings();
        if (fromSearch || action == "settings-more" || action == "edit-card") {
            if (auto* body = Root("settings-root")->QuerySelector(".settings-page")) {
                body->SetScrollTop(0);
                if (!card.empty()) {
                    auto* field = body->QuerySelector("[data-setting='widget_vis_mode:" + card + "']");
                    if (!field) field = body->QuerySelector("[data-setting='widget_enabled:" + card + "']");
                    if (field) {
                        auto* row = field->Closest(".setting-row");
                        auto* match = row ? row : field;
                        match->SetClass("matched-card", true);
                        if (!field->HasAttribute("disabled")) field->Focus();
                        const float offset = match->GetAbsoluteTop() - body->GetAbsoluteTop();
                        if (offset < 0 || offset + match->GetOffsetHeight() > body->GetClientHeight())
                            match->ScrollIntoView(offset < 0);
                    }
                } else if (auto* match = destination ? body->QuerySelector(destination) : nullptr) {
                    auto* row = match->Closest(".setting-row");
                    if (!shortcutSelector.empty()) {
                        (row ? row : match)->SetClass("matched-card", true);
                        match->Focus();
                    }
                    (row ? row : match)->ScrollIntoView(true);
                }
            }
        }
    } else if (action == "close-settings") {
        FinishBindCapture();
        if (m_state) {
            m_state->ui.showMenu = false;
        }
    } else if (action == "open-settings" || action == "open-replay-settings") {
        if (action == "open-replay-settings") {
            if (m_history.IsVisible()) HideHistory(PanelExit::Switch);
            if (m_proPanel.IsVisible()) HideProPanel(PanelExit::Switch);
            if (m_insights.IsVisible()) HideInsights(PanelExit::Switch);
            FinishBindCapture();
            m_showBallchasingToken = false;
            m_settingsPage = SettingsPage::Replays;
            m_settingsSearch.clear();
        }
        OpenSettings();
    } else if (action == "help-discord") {
        ShellExecuteA(nullptr, "open", "https://discord.gg/CxMYAR4aUz", nullptr, nullptr, SW_SHOWNORMAL);
    } else if (action == "open-player-tracker") {
        const std::string url = Attribute(target, "data-url");
        if (url.rfind("https://rocketleague.tracker.network/rocket-league/profile/", 0) == 0) {
            if (m_telemetry) m_telemetry->RecordMilestone(TelemetryManager::Milestone::PlayerLookup);
            ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    } else if (action == "open-ballchasing-url") {
        const std::string url = Attribute(target, "data-url");
        if (url.rfind("https://ballchasing.com/", 0) == 0) {
            ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    } else if (action == "replay-review-private" || action == "replay-review-discard") {
        ReviewReplayUpload(target, action == "replay-review-discard");
    } else if (action == "retry-failed-uploads") {
        if (!m_dbManager) {
            ShowToast("Can't retry uploads. The database is unavailable.", Toast::Error);
            return;
        }
        m_dbManager->AsyncRetryFailedReplayUploads();
        ShowToast("Retry requested. Uploads still respect Ballchasing's limits.", Toast::Info);
    } else if (action == "update-app") {
        m_showUpdatePrompt = false;
        if (m_state && !m_state->ui.updateDownloading) ExternalUpdaterLauncher::StartInteractiveUpdate(*m_state);
        if (m_config.second_monitor_mode) RebuildDashboard();
        if (m_state && m_state->ui.showMenu) RebuildSettings();
    } else if (action == "dismiss-update") {
        m_showUpdatePrompt = false;
        RebuildDashboard();
    } else if (action == "open-announcement-link") {
        const std::string url = Attribute(target, "data-url");
        if (RemoteConfig::IsAllowedAnnouncementLinkUrl(url)) {
            ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    } else if (action == "dismiss-announcement") {
        const std::string id = Attribute(target, "data-announcement-id");
        if (!id.empty()) {
            if (m_remoteConfig) m_remoteConfig->DismissAnnouncement(id);
            if (m_config.second_monitor_mode) RebuildDashboard();
            if (m_state && m_state->ui.showMenu) RebuildSettings();
        }
    } else if (action == "dashboard-collapse") {
        ToggleDashboardWidget(WidgetFromDom(Attribute(target, "data-widget")));
    } else if (action == "dashboard-edit") {
        if (m_state) {
            const bool fromSettings = target->Closest(".settings-window") != nullptr;
            const bool enabling = fromSettings || !m_state->ui.dashboardLayoutEditMode;
            if (fromSettings) m_state->ui.showMenu = false;
            m_state->ui.dashboardLayoutEditMode = enabling;
            if (!enabling) Config::RequestSave();
        }
        RebuildVisibleUi();
    } else if (action == "fit-dashboard" || action == "reset-dashboard") {
        const bool fit = action == "fit-dashboard";
        DashboardLayout::LayoutConfig next;
        auto result = DashboardFit::Fits;
        if (fit) {
            auto* content = Root("dashboard-content");
            if (!content || !m_state || m_state->ui.dashboardLayoutEditMode) {
                ShowToast("Finish editing the dashboard first.", Toast::Info);
                return;
            }
            next = m_config.dashboard_layout;
            result = FitColumns(*content, next, m_config.previous_games_limit);
            if (result == DashboardFit::Fits || result == DashboardFit::TooSmall) {
                ShowToast(result == DashboardFit::Fits ? "All cards already fit." : "Widen the dashboard or collapse a card in Edit layout.", Toast::Info);
                return;
            }
        }
        auto undo = [this, layout = m_config.dashboard_layout, hideNames = m_config.streaming_hide_names, fit] {
            Config::Update([&](ConfigData& c) {
                c.dashboard_layout = layout;
                if (!fit) c.streaming_hide_names = hideNames;
            });
            m_config = Config::Read();
            RebuildDashboard();
            if (m_state->ui.showMenu) RebuildSettings();
        };
        Config::Update([&](ConfigData& c) {
            if (fit)
                c.dashboard_layout = std::move(next);
            else
                LayoutPresets::Reset(c, true, static_cast<float>(m_width), static_cast<float>(m_height), m_dpiScale);
        });
        m_config = Config::Read();
        RebuildDashboard();
        if (m_state->ui.showMenu) RebuildSettings();
        ShowUndoToast(!fit ? "Dashboard layout reset." : result == DashboardFit::Folded ? "Balanced the dashboard and collapsed extra cards."
                                                                                        : "Balanced the dashboard columns.",
                      std::move(undo));
    } else if (action == "overlay-toggle-toolbox") {
        Config::Update([](ConfigData& c) { c.overlay_layout.toolboxOpen = !c.overlay_layout.toolboxOpen; }, true);
        m_config = Config::Read();
        RebuildOverlay();
    } else if (action == "overlay-close-toolbox") {
        Config::Update([](ConfigData& c) { c.overlay_layout.toolboxOpen = false; }, true);
        m_config = Config::Read();
        RebuildOverlay();
    } else if (action == "reset-overlay") {
        auto undo = [this, layout = m_config.overlay_layout, hideNames = m_config.streaming_hide_names] {
            Config::Update([&](ConfigData& c) {
                c.overlay_layout = layout;
                c.streaming_hide_names = hideNames;
            });
            m_config = Config::Read();
            RebuildOverlay();
            if (m_state->ui.showMenu) RebuildSettings();
        };
        Config::Update([this](ConfigData& c) { LayoutPresets::Reset(c, false, static_cast<float>(m_width), static_cast<float>(m_height), m_dpiScale); });
        m_config = Config::Read();
        RebuildOverlay();
        if (m_state->ui.showMenu) RebuildSettings();
        ShowUndoToast("Overlay layout reset.", std::move(undo));
    } else if (action == "reset-fonts") {
        const auto refresh = [this] {
            m_config = Config::Read();
            UpdateThemeProperties();
            RebuildSettings();
        };
        auto undo = [refresh, ui = m_config.font_ui, mono = m_config.font_mono, display = m_config.font_display] {
            Config::Update([&](ConfigData& c) {
                c.font_ui = ui;
                c.font_mono = mono;
                c.font_display = display;
            });
            refresh();
        };
        Config::Update([](ConfigData& c) { c.ResetFonts(); });
        refresh();
        ShowUndoToast("Fonts reset to default.", std::move(undo));
    } else if (action == "graph-other-playlist") {
        const auto& playlist = m_liveModel.MmrGraph().alternate_category;
        if (m_state && !playlist.empty()) {
            SelectGraphPlaylist(*m_state, m_config, playlist);
            RebuildVisibleUi(false);
        }
    } else if (action == "graph-pan-older") {
        PanGraph(-1);
    } else if (action == "graph-pan-newer") {
        PanGraph(1);
    } else if (action == "capture-bind") {
        const int value = std::atoi(Attribute(target, "data-bind").c_str());
        if (value >= static_cast<int>(BindCaptureTarget::KeyOverlay) && value <= static_cast<int>(BindCaptureTarget::GamepadGraphPanRight) &&
            m_inputCaptureService.ActiveTarget() != static_cast<BindCaptureTarget>(value)) {
            BeginBindCapture(static_cast<BindCaptureTarget>(value));
        }
        RebuildSettings();
    } else if (action == "cancel-bind") {
        FinishBindCapture();
        RebuildSettings();
    } else if (action == "clear-bind") {
        FinishBindCapture();
        const int value = std::atoi(Attribute(target, "data-bind").c_str());
        if (value >= static_cast<int>(BindCaptureTarget::KeyOverlay) && value <= static_cast<int>(BindCaptureTarget::GamepadGraphPanRight)) ClearBind(static_cast<BindCaptureTarget>(value));
        m_config = Config::Read();
        RebuildSettings();
    } else if (action == "toggle-token") {
        m_showBallchasingToken = !m_showBallchasingToken;
        RebuildSettings();
    } else if (action == "edit-color") {
        m_themeEditor.CommitColorPick();
        const std::string key = Attribute(target, "data-color-key");
        m_themeEditor.m_editColorKey = ThemeColorForKey(m_config, key) ? key : std::string{};
        m_themeEditor.m_colorPickerGradientHue = -1;
        RebuildSettings();
        if (auto* root = Root("settings-root")) {
            if (auto* el = root->QuerySelector("#active-color-editor")) {
                el->ScrollIntoView(false);
                m_controlMotion.Unfold(root, "active-color-editor");
            }
        }
    } else if (action == "close-color-editor") {
        m_themeEditor.CommitColorPick();
        m_controlMotion.Fold(Root("settings-root"), "active-color-editor");
        m_themeEditor.m_editColorKey.clear();
        RebuildSettings();
    } else if (action == "confirm-replay-upload") {
        Config::Update([](ConfigData& c) { c.ballchasing_upload_notice_accepted = true; c.auto_upload_replays = true; });
        m_confirmReplayUploads = false;
        m_config = Config::Read();
        RebuildSettings();
    } else if (action == "cancel-replay-upload") {
        m_confirmReplayUploads = false;
        RebuildSettings();
    } else if (action == "camera-preset-export") {
        wchar_t fileName[32768] = L"rocket-league-camera.json";
        OPENFILENAMEW dialog{};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = m_hwnd;
        dialog.lpstrFilter = L"JSON files (*.json)\0*.json\0All files (*.*)\0*.*\0";
        dialog.lpstrFile = fileName;
        dialog.nMaxFile = static_cast<DWORD>(std::size(fileName));
        dialog.lpstrTitle = L"Export camera preset";
        dialog.lpstrDefExt = L"json";
        dialog.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetSaveFileNameW(&dialog)) {
            StartBackgroundTask("Exporting camera preset...", [this, path = std::filesystem::path(fileName)](std::stop_token) -> std::function<void()> {
                auto result = RocketLeagueCameraPresets::Export(path);
                return [this, result = std::move(result)] { ShowToast(result.message, result.ok ? Toast::Success : Toast::Error); };
            });
        }
    } else if (action == "camera-preset-import") {
        const std::string selectedPath = PromptForFile(m_hwnd, L"Import camera preset", L"JSON files (*.json)", L"*.json");
        if (!selectedPath.empty() &&
            MessageBoxW(m_hwnd, L"Import camera settings into the last account launched in Rocket League? This is not necessarily the account selected in OmniStats. Rocket League must be closed. A backup will be created before updating.",
                        L"Import camera preset", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES) {
            StartBackgroundTask("Importing camera preset...", [this, path = std::filesystem::u8path(selectedPath)](std::stop_token) -> std::function<void()> {
                auto result = RocketLeagueCameraPresets::Import(path);
                return [this, result = std::move(result)] { ShowToast(result.message, result.ok ? Toast::Success : Toast::Error); };
            });
        }
    } else if (action == "open-data-folder") {
        const auto path = Storage::GetDataDirectory();
        ShellExecuteA(nullptr, "open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (action == "export-data" || action == "export-matches" || action == "backup-database") {
        if (!m_dbManager) {
            ShowToast("Export failed: database is unavailable.", Toast::Error);
        } else {
            const auto scope = action == "backup-database"  ? LocalDataExport::Backup
                               : action == "export-matches" ? LocalDataExport::Matches
                                                            : LocalDataExport::Full;
            StartBackgroundTask("Saving local data...", [this, db = m_dbManager, scope](std::stop_token) -> std::function<void()> {
                std::string exportPath, error;
                const bool ok = db->ExportLocalData(scope, exportPath, error);
                return [this, ok, scope, exportPath = std::move(exportPath), error = std::move(error)] {
                    if (!ok) {
                        ShowToast("Export failed: " + error, Toast::Error);
                        return;
                    }
                    const bool backup = scope == LocalDataExport::Backup;
                    ShowToast(backup ? "Saved database backup." : "Exported local history.");
                    const std::string arg = "/select,\"" + exportPath + (backup ? "omnistats.db\"" : "matches.json\"");
                    ShellExecuteA(nullptr, "open", "explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
                };
            });
        }
    } else if (action == "merge-database") {
        if (!m_dbManager) {
            ShowToast("Merge failed: database is unavailable.", Toast::Error);
        } else {
            const std::string selectedPath = PromptForFile(m_hwnd, L"Select OmniStats Database to Merge", L"SQLite Database (*.db)", L"*.db");
            if (!selectedPath.empty()) {
                StartBackgroundTask("Merging database...", [this, db = m_dbManager, selectedPath](std::stop_token) -> std::function<void()> {
                    auto result = db->MergeDatabase(selectedPath);
                    return [this, result = std::move(result)] { FinishDatabaseMerge(result); };
                });
            }
        }
    } else if (action == "delete-history" || action == "retry-history-review") {
        if (action == "delete-history") m_dataReviewOpener = target->GetObserverPtr();
        ReviewHistoryDeletion();
    } else if (action == "cancel-delete-history" || action == "cancel-restore-backup") {
        CancelDataReview();
    } else if (action == "confirm-delete-history") {
        if (m_confirmDeleteHistory && m_historyReview) DeleteLocalHistory();
    } else if (action == "show-log") {
        const std::string path = Storage::GetDataDirectory() + Storage::APP_NAME + "_log.txt";
        const std::string arg = "/select,\"" + path + "\"";
        ShellExecuteA(nullptr, "open", "explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
    } else if (action == "create-support-bundle") {
        StartBackgroundTask("Creating support bundle...", [this](std::stop_token) -> std::function<void()> {
            std::string bundlePath, error;
            const bool ok = SupportBundle::CreateSupportBundle(bundlePath, error, m_remoteConfig.get());
            return [this, ok, bundlePath = std::move(bundlePath), error = std::move(error)] {
                if (!ok) {
                    ShowToast("Couldn't create the support bundle: " + (error.empty() ? "unknown error" : error), Toast::Error);
                    return;
                }
                ShowToast("Saved support bundle to Desktop.");
                const std::string arg = "/select,\"" + bundlePath + "\"";
                ShellExecuteA(nullptr, "open", "explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
            };
        });
    } else if (action == "streaming-colors-reset" || action.rfind("streaming-color-reset:", 0) == 0 || action.rfind("streaming-color:", 0) == 0) {
        if (action == "streaming-colors-reset") {
            Config::Update([](ConfigData& c) {
                for (const auto& color : Streaming::ColorOverrides())
                    (c.*color.value).clear();
            });
        } else {
            const bool reset = action.rfind("streaming-color-reset:", 0) == 0;
            const auto key = action.substr(reset ? std::string_view("streaming-color-reset:").size() : std::string_view("streaming-color:").size());
            const auto fields = Streaming::ColorOverrides();
            const auto field = std::find_if(fields.begin(), fields.end(), [&](const auto& color) { return key == color.key; });
            if (field == fields.end()) return;
            std::string selected;
            if (!reset) {
                const auto config = Config::Read();
                const auto& override = config.*field->value;
                const auto initial = Streaming::IsValidColorOverride(override) ? override : CssColor(config.*field->fallback);
                const unsigned rgb = std::strtoul(initial.substr(1, 6).c_str(), nullptr, 16);
                COLORREF custom[16]{};
                CHOOSECOLORW dialog{};
                dialog.lStructSize = sizeof(dialog);
                dialog.hwndOwner = m_hwnd;
                dialog.lpCustColors = custom;
                dialog.rgbResult = RGB((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255);
                dialog.Flags = CC_RGBINIT | CC_FULLOPEN;
                if (!ChooseColorW(&dialog)) return;
                char hex[8]{};
                std::snprintf(hex, sizeof(hex), "#%02X%02X%02X", GetRValue(dialog.rgbResult), GetGValue(dialog.rgbResult), GetBValue(dialog.rgbResult));
                selected = hex;
            }
            Config::Update([&](ConfigData& c) { c.*field->value = selected; });
        }
        m_config = Config::Read();
        RebuildSettings();
    } else if (action == "streaming-rotate-key" || action == "cancel-rotate-key") {
        m_confirmRotateKey = action == "streaming-rotate-key";
        RebuildSettings();
    } else if (action == "restore-backup") {
        if (!m_backups) return;
        const auto backup = std::ranges::find(*m_backups, Attribute(target, "data-file"), &database::AutoBackup::Entry::name);
        if (backup == m_backups->end()) return;
        m_confirmRestore = *backup;
        m_dataReviewOpener = target->GetObserverPtr();
        RebuildSettings();
    } else if (action == "confirm-restore-backup") {
        if (m_confirmRestore) RestoreBackup();
    } else if (action == "confirm-rotate-key") {
        m_confirmRotateKey = false;
        const auto token = Streaming::GenerateToken();
        if (token.empty()) {
            ShowToast("Couldn't generate a streaming key.", Toast::Error);
            return;
        }
        Config::Update([&](ConfigData& c) { c.streaming_token = token; });
        m_config = Config::Read();
        RebuildSettings();
        ShowToast("Streaming key regenerated. Copy new URLs for all OBS sources.");
    } else if (action == "streaming-copy-local" || action == "streaming-copy-lan" || action == "streaming-preview") {
        const auto c = Config::Read();
        if (!c.streaming_enabled || !m_state || Streaming::ServerState(*m_state->status, c) != 1) return;
        std::string address = "127.0.0.1";
        if (action == "streaming-copy-lan") {
            if (!c.streaming_lan) return;
            address = Attribute(target, "data-address");
            const auto addresses = Streaming::LanAddresses();
            if (std::find(addresses.begin(), addresses.end(), address) == addresses.end()) return;
        }
        const auto url = action == "streaming-preview" ? Streaming::PreviewUrl(*m_state->status, c) : Streaming::SourceUrl(c, address);
        if (url.empty()) return;
        if (action == "streaming-preview") {
            if (!m_systemInterface.OpenBrowser(url))
                ShowToast("Couldn't open the browser preview. Try again.", Toast::Error);
        } else {
            CopyText(url, "Browser source URL copied.", target);
        }
    } else if (action == "copy-diagnostics-summary") {
        CopyText(SupportBundle::BuildDiagnosticsSummary(), "Copied diagnostics summary to clipboard.", target);
    } else if (action == "statsapi-check") {
        CheckStatsApi(StatsApiAction::Check);
        RebuildSettings();
    } else if (action == "statsapi-fix") {
        CheckStatsApi(StatsApiAction::ManualRepair);
        RebuildSettings();
    } else if (action == "statsapi-browse") {
        BrowseStatsApiPath();
        RebuildSettings();
    }
}

void RmlUiController::ReviewReplayUpload(Rml::Element* target, bool discard) {
    if (!m_dbManager || !m_state) {
        ShowToast("Can't update the upload queue. The database is unavailable.", Toast::Error);
        return;
    }
    int64_t id;
    {
        std::lock_guard lock(m_state->status->replayUploadMutex);
        id = m_state->status->replayUploadStatus.reviewId;
    }
    if (id <= 0 || Attribute(target, "data-review-id") != std::to_string(id)) {
        ShowToast("The upload queue changed. Review the file again.", Toast::Info);
        m_deferredSettingsRefresh = true;
        return;
    }

    std::string destination;
    if (!discard) {
        const auto saved = Config::Read();
        // A click can arrive before a changed account or consent setting has reached the page.
        if (saved.ballchasing_token == m_config.ballchasing_token && Config::HasCurrentConsent(saved) &&
            saved.auto_upload_replays && saved.ballchasing_upload_notice_accepted &&
            !m_state->status->ballchasingTokenRejected.load() &&
            Attribute(target, "data-config-revision") == std::to_string(Config::Revision())) {
            destination = ReplayDestinationFingerprint(saved.ballchasing_token);
        }
        if (destination.empty()) {
            ShowToast("Check the current account and upload settings before approving this replay.", Toast::Info);
            m_deferredSettingsRefresh = true;
            return;
        }
    }
    StartBackgroundTask("Updating upload queue...", [this, db = m_dbManager, id, destination = std::move(destination)](std::stop_token) -> std::function<void()> {
        const bool saved = db->ResolveReplayReview(id, destination);
        return [this, saved, discard = destination.empty()] {
            if (!saved)
                ShowToast("Couldn't save your choice. Check the upload queue and try again.", Toast::Error);
            else
                ShowToast(discard ? "Upload discarded. The replay stays on your PC." : "Replay queued for private upload.", Toast::Success);
        };
    });
}

void RmlUiController::HandleInput(Rml::Element* target) {
    const std::string key = Attribute(target, "data-setting");
    if (key.empty()) return;

    // RmlUi text and range controls emit change events during editing.
    // Update their values without replacing the focused control.
    const std::string value = ControlValue(target);
    if (key == "settings_search") {
        // The settings hash already tracks the query. Do not request a
        // structural overlay/dashboard rebuild on every keystroke.
        m_searchSelection = -1;
        m_settingsSearch = value;
        return;
    }
    if (key.rfind("theme_", 0) == 0) {
        m_themeEditor.HandleInput(key, value);
        return;
    }

    if (key == "ballchasing_token") {
        if (value == m_config.ballchasing_token) return;
        m_pendingBallchasingToken = value;
        Config::Update([&](ConfigData& c) { c.ballchasing_token = value; });
        if (m_config.auto_upload_replays) m_deferredSettingsRefresh = true;
    } else if (key == "statsapi_path") {
        // Validate the completed path on blur, not after each character.
        return;
    } else if (key == "history_with") {
        m_history.model.SetWithPlayer(value);
        TriggerHistoryQuery(false, false, true);
        return;
    } else if (key == "history_against") {
        m_history.model.SetAgainstPlayer(value);
        TriggerHistoryQuery(false, false, true);
        return;
    } else if (key == "history_arena") {
        m_history.model.SetArenaFilter(value);
        TriggerHistoryQuery(false, false, true);
        return;
    } else if (key == "history_search") {
        m_history.model.SetNameSearch(value);
        TriggerHistoryQuery(false, false, true);
        return;
    } else if (key == "accounts_add_id") {
        m_accounts.model.SetAddAccountId(value);
        return;
    } else if (key == "accounts_add_nickname") {
        m_accounts.model.SetAddNickname(value);
        return;
    } else if (key == "accounts_rename_input") {
        m_accounts.model.SetRenameValue(value);
        return;
    } else if (key == "player_scout_tag") {
        m_playerNote.model.SetTagDraft(value);
        return;
    } else if (key == "poll_comment") {
        if (m_poll) m_poll->answer.comment = value;
        return;
    } else if (key == "player_note_text") {
        m_playerNote.model.SetDraft(value);
        m_renderDirty = true;
        return;
    } else {
        return;
    }

    m_config = Config::Read();
}

void RmlUiController::SelectIdentity(const std::string& primaryId) {
    const bool changed = primaryId != EffectivePrimaryId();
    if (m_state) {
        m_state->mailbox->Post(::SelectIdentity{primaryId});
        m_state->ui.graphAccount.clear();
        if (changed) m_state->ui.showLifetimeGraph = true;
        m_state->ui.graphOffset = 0;
    }
    m_deferredSelectRebuild = true;
}

void RmlUiController::SetCardEnabled(DashboardLayout::WidgetId widget, bool enabled) {
    const bool tournament = widget == DashboardLayout::WidgetId::Tournaments;
    if (tournament && (m_config.second_monitor_mode || !m_accountClient || !m_accountClient->IsSignedIn(m_config))) return;
    if (m_state && m_state->ui.showMenu) m_layoutMotion.Capture(Root("settings-root"));
    Config::Update([&](ConfigData& c) {
        WidgetSettings::SetEnabled(c, widget, c.second_monitor_mode, enabled, static_cast<float>(m_width), static_cast<float>(m_height));
    });
    if (m_telemetry) m_telemetry->RecordMilestone(TelemetryManager::Milestone::SettingsChanged);
    if (tournament && m_tournamentService) m_tournamentService->RequestRefresh();
    m_config = Config::Read();
    RebuildVisibleUi(false, true);
}

void RmlUiController::HandleChange(Rml::Element* target, Rml::Event& event) {
    const std::string key = Attribute(target, "data-setting");
    if (key.empty()) return;
    if (key.rfind("theme_", 0) == 0) {
        HandleInput(target);
        return;
    }
    if (event.GetType() != "blur" &&
        (key == "settings_search" || key == "ballchasing_token" || key == "statsapi_path" ||
         key == "history_with" || key == "history_against" || key == "history_arena" || key == "history_search" ||
         key == "accounts_add_id" || key == "accounts_add_nickname" || key == "accounts_rename_input" || key == "player_note_text" || key == "player_scout_tag" || key == "poll_comment")) {
        HandleInput(target);
        return;
    }
    std::string value = ControlValue(target);
    // RmlUi dispatches change for programmatic select values too.
    if (key == "layout_preset" && value == LayoutPresets::Current(m_config)) return;
    if (key == "gamemode_breakdown_scope" && value == GamemodeScopeValue(m_config)) return;
    if (key == "mmr_category" && target->HasAttribute("data-attr-value") && m_state &&
        StringToMmrCategory(value) == m_state->ui.rosterMmrCategory) return;
    if (key == "card_text_widget") {
        m_cardTextWidget = WidgetFromDom(value);
        m_deferredSelectRebuild = true;
        return;
    }
    const bool checked = EventChecked(event, target);
    if (key == "remember_stats_api_repair") return;
    if (key == "identity") {
        SelectIdentity(value);
        return;
    }
    if (key == "graph_playlist") {
        if (!m_state) return;
        if (target->HasAttribute("data-attr-value") && StringToMmrCategory(value) == m_state->ui.graphMmrCategory) return;
        SelectGraphPlaylist(*m_state, m_config, value);
        m_deferredSelectRebuild = true;
        return;
    }
    if (key == "dejavu_account") {
        m_dejaVuAccount = value;
        return;
    }

    if (key == "auto_upload_replays" && checked && !m_config.ballchasing_upload_notice_accepted) {
        m_confirmReplayUploads = true;
        RebuildSettings();
        return;
    }
    if (key == "statsapi_path") {
        std::string normalized;
        if (!ValidateStatsApiPath(value, normalized, m_statsApiPathError)) {
            RebuildSettings();
            return;
        }
        value = std::move(normalized);
        m_statsApiPathError.clear();
    }

    if (key.starts_with("widget_enabled:")) {
        SetCardEnabled(WidgetFromDom(key.substr(15)), checked);
        return;
    }
    if (key == "run_on_startup" && Config::SetWindowsAutoStart(checked) != ERROR_SUCCESS) {
        ShowToast("Windows couldn't change the startup setting. Check your permissions and try again.", Toast::Error);
        RebuildSettings();
        return;
    }
    if (key == "layout_preset" || key == "display_mode" || key.starts_with("widget_vis_mode:"))
        m_layoutMotion.Capture(Root("settings-root"));
    Config::Update([&](ConfigData& c) {
        if (key == "layout_preset") {
            LayoutPresets::Apply(c, value, static_cast<float>(m_width), static_cast<float>(m_height), m_dpiScale);
        } else if (key == "widget_text_percent") {
            c.card_text_percent[static_cast<size_t>(m_cardTextWidget)] = ConfigData::NormalizeCardTextPercent(std::atoi(value.c_str()));
        } else if (key == "display_mode")
            c.second_monitor_mode = value == "dashboard";
        else if (key == "show_extra_playlists") {
            c.show_extra_playlists = checked;
        } else if (key == "ui_scale")
            c.ui_scale = SanitizedUiScale(std::strtof(value.c_str(), nullptr));
        else if (key == "speed_units")
            c.imperial_units = value == "imperial";
        else if (key == "crossbar_display_mode")
            c.crossbar_display_mode = value == "speed" ? "speed" : "raw";
        else if (key == "statsapi_path")
            c.rocket_league_stats_api_config_path = value;
        else if (key.rfind("widget_vis_", 0) == 0 || key.rfind("overlay_vis_", 0) == 0) {
            const bool perWidget = key.rfind("widget_vis_", 0) == 0;
            const size_t prefixLength = perWidget ? std::string_view("widget_vis_").size() : std::string_view("overlay_vis_").size();
            const size_t colon = key.find(':');
            if (colon != std::string::npos && colon >= prefixLength && colon + 1 < key.size()) {
                const auto field = std::string_view(key).substr(prefixLength, colon - prefixLength);
                const auto id = key.substr(colon + 1);
                if (perWidget) {
                    const auto widget = WidgetFromDom(id);
                    auto vis = OverlayLayout::GetWidgetVisibility(c.overlay_layout, widget);
                    ApplyVisibilityControl(vis, field, value, checked);
                    c.overlay_layout.widgetVisibility[widget] = vis;
                } else {
                    for (auto& container : c.overlay_layout.containers) {
                        if (container.id != id) continue;
                        ApplyVisibilityControl(container.visibility, field, value, checked);
                        break;
                    }
                    OverlayLayout::Sanitize(c.overlay_layout);
                }
            }
        } else {
            Config::ApplyControl(c, key, value, checked);
        }

        // The rank table is a fixed-column layout, so enabling or disabling a
        // playlist changes how much room it needs. Drop the persisted size and
        // let the container re-fit to the new column count.
        if (key.rfind("show_lobby_rank_", 0) == 0 || key == "show_extra_playlists") {
            for (auto& container : c.overlay_layout.containers) {
                const bool hasLobbyRanks =
                    std::find(container.widgets.begin(), container.widgets.end(),
                              DashboardLayout::WidgetId::LobbyRanks) != container.widgets.end();
                if (!hasLobbyRanks) continue;
                container.w = 0.0f;
                container.h = 0.0f;
            }
        }
    });
    if (m_telemetry) m_telemetry->RecordMilestone(TelemetryManager::Milestone::SettingsChanged);
    if (key == "tournament_region" && m_tournamentService) m_tournamentService->RequestRefresh();

    if (key == "mmr_category" && m_state) {
        m_state->ui.SelectRosterCategory(StringToMmrCategory(value), m_state->liveMatch->GetSnapshot()->activeMatchGeneration);
    }
    if (key == "graph_default_lifetime" && m_state) {
        m_state->ui.showLifetimeGraph = checked;
        m_state->ui.graphOffset = 0;
    }
    m_config = Config::Read();
    if (m_state) m_state->ui.UpdateRankCategories(m_config, *m_state->liveMatch->GetSnapshot());
    if (key == "statsapi_path") CheckStatsApi(StatsApiAction::Check);
    if (target && target->GetTagName() == "select") {
        // Changing a <select> in settings dispatches a synchronous `change`
        // event from inside WidgetDropDown::ProcessEvent. Rebuilding the DOM
        // here would destroy the <select> before WidgetDropDown finishes
        // closing its selection box, causing a use-after-free crash.
        // Defer any scale update and UI rebuild to the next Update() cycle.
        m_deferredSelectRebuild = true;
        return;
    }
    RebuildVisibleUi(false, true);
}

void RmlUiController::BeginBindCapture(BindCaptureTarget target) {
    if (!m_state) return;
    if (m_state->ui.showMenu) m_lastShowMenu = true;
    m_inputCaptureService.BeginCapture(m_state, target);
}

void RmlUiController::FinishBindCapture() {
    m_inputCaptureService.FinishCapture(m_state);
}

void RmlUiController::ClearBind(BindCaptureTarget target) {
    m_inputCaptureService.ClearBind(target);
}

void RmlUiController::UpdateInputCapture() {
    if (m_inputCaptureService.Update(m_state)) {
        m_config = Config::Read();
        RebuildSettings();
    }
}
