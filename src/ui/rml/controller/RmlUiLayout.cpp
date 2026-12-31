#include "ui/rml/RmlUiPch.hpp"
#include "ui/config/LayoutPresets.hpp"
#include "ui/config/WidgetSettings.hpp"
#include "ui/rml/widgets/TournamentWidget.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include "ui/rml/controller/UiMotion.hpp"
#include "ui/rml/presenters/ReleaseBanners.hpp"
#include <shobjidl.h>
#include <commdlg.h>

#include "core/config/AppVersion.hpp"
#include "utils/Storage.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "database/DatabaseManager.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include "network/api/AccountClient.hpp"
#include <mutex>
#include <string>
#include <vector>
#include "network/api/RemoteConfig.hpp"
#include "network/omninet/OmniNet.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#include "ui/Formatting.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/backend/RmlInputWin32.hpp"

#include "ui/rml/controller/RmlUiHelpers.hpp"

using namespace RmlUiDetail;

namespace {
    struct HudGuide {
        const char* label;
        int left, top, width, height;
    };
    constexpr HudGuide kCar{"Car", 32, 30, 36, 70};
    constexpr HudGuide kBoost{"Boost", 80, 70, 20, 30};
    constexpr HudGuide kChat{"Chat", 0, 4, 26, 26};
    constexpr HudGuide kHudGuides[] = {{"Score", 35, 0, 30, 15}, kCar, kBoost, kChat};

    bool HasRankHint(DashboardLayout::WidgetId id) {
        using Id = DashboardLayout::WidgetId;
        return id == Id::LiveRoster || id == Id::LobbyRanks || id == Id::RankProgress;
    }

    std::string RankSourceHintRml(bool interactive, std::string_view unlessVisible = {}) {
        std::string rml = R"(<div class='rank-source-hint row' data-if="rank_source_hint.message != '')";
        if (!unlessVisible.empty()) rml.append(" && !").append(unlessVisible);
        rml += R"("><div class='grow'>{{rank_source_hint.message}}</div>)";
        if (interactive)
            rml += R"(<button class='primary compact' data-attr-data-action='rank_source_hint.action'>{{rank_source_hint.button}}</button>)";
        return rml + "</div>";
    }

    // RmlUi keeps hidden data-for templates in the DOM, so selectors must match the generated elements only.
    constexpr auto kRosterTeamsRml =
        R"(<div class='muted label' data-if='!roster.has_players'>Waiting for players...</div>)"
        R"(<div class='glance-columns' data-if='roster.has_players'><div data-for='team : roster.teams' data-attr-class='team.css_class'><div class='team-header'><div class='grow value'>{{team.label}}</div>)";

    constexpr auto kRosterPlayerRml =
        R"(</div><div class='muted label' data-if='team.players.size == 0'>Waiting for players...</div>)"
        R"(<div class='player-row' data-for='player : team.players' data-class-self='player.self'>)"
        R"(<div class='player-crest' data-if="player.rank_icon != ''"><span class='rank-badge tooltip-host'><img class='rank-icon' data-attr-src='player.rank_icon'/>)"
        R"(<img class='division-emblem' data-if="player.division_icon != ''" data-attr-src='player.division_icon' data-attr-data-rank-color='player.rank_color'/>)"
        R"(<span class='tooltip-bubble' data-if="player.rank_tip != ''">{{player.rank_tip}}</span></span></div>)"
        R"(<div class='player-identity'><div class='player-headline'><span class='value player-name-text' data-class-player-link="player.profile_action != ''" data-attr-data-action='player.profile_action' data-attr-data-pid='player.profile_id' data-attr-data-name='player.name'>{{player.name}}</span>)";

    constexpr auto kPlatformAndScoutRml =
        R"(<span data-attr-class='player.platform_class' data-if="player.platform_class != ''">{{player.platform}}</span>)"
        R"(<span data-for='scout : player.scout' data-attr-class='scout.css_class' data-attr-data-action="'player-note-open'" data-attr-data-pid='player.primary_id' data-attr-data-name='player.name'>{{scout.label}})"
        R"(<span class='tooltip-bubble note-preview' data-if='scout.has_preview'>{{scout.preview}}</span></span>)";

    constexpr auto kPlayerStatsRml =
        R"(<span data-for='tag : player.tags' data-attr-class="'chip chip-tag'">{{tag.text}}</span>)"
        R"(<div class='player-counts' data-if="player.match_count != '' || player.wins != ''"><span class='chip player-count' data-if="player.match_count != ''">{{player.match_count}}</span>)"
        R"(<span class='chip player-count' data-if="player.wins != ''">{{player.wins}}</span></div>)";

    constexpr auto kEncountersRml =
        R"(<div class='label encounter encounter-with tooltip-host' data-if="player.with_record != ''">{{player.with_record}}<span class='tooltip-bubble align-right'>{{player.with_tip}}</span></div>)"
        R"(<div class='label encounter encounter-against tooltip-host' data-if="player.against_record != ''">{{player.against_record}}<span class='tooltip-bubble align-right'>{{player.against_tip}}</span></div>)";

    constexpr auto kLobbyRanksRml =
        R"(<div class='lobby-rank-table'><div class='player-row lobby-rank-row lobby-rank-header' data-if='lobby_ranks.rows.size != 0'><div class='player-name'><div class='lobby-rank-heading'>Name</div></div>)"
        R"(<div data-for='column : lobby_ranks.columns' data-attr-class="'lobby-rank-cell'"><div class='lobby-rank-heading'>{{column.text}}</div></div></div>)"
        R"(<div class='player-row lobby-rank-row' data-for='player : lobby_ranks.rows' data-class-self='player.self'><div class='player-name'><span class='value'>{{player.name}}</span>)"
        R"(<div data-attr-class='player.platform_class' data-if="player.platform_class != ''">{{player.platform}}</div></div>)"
        R"(<div data-for='cell : player.cells' data-attr-class="'lobby-rank-cell tooltip-host'" data-attr-data-rank-color='cell.color'><div class='lobby-rank-value'>)"
        R"(<div class='mono' data-if="cell.rank != ''">{{cell.rank}}</div><div class='lobby-rating' data-if="cell.rating != ''"><span class='mono'>{{cell.rating}}</span>)"
        R"(<span class='lobby-rank-matches' data-if="cell.matches != ''">{{cell.matches}}</span></div>)"
        R"(<div data-if="cell.placeholder != ''">{{cell.placeholder}}</div></div><span class='tooltip-bubble' data-if="cell.tooltip != ''">{{cell.tooltip}}</span></div></div>)"
        R"(<div class='muted label' data-if='lobby_ranks.rows.size == 0'>No lobby ratings yet.</div></div>)";

    constexpr auto kRankProgressRml =
        R"(<div class='rank-progress' data-if='rank_progress.available'><div class='row rank-progress-names'>)"
        R"(<span class='rank-progress-tier' data-attr-data-rank-color='rank_progress.rank_color'>{{rank_progress.rank}}</span>)"
        R"(<span class='label' data-if='rank_progress.placement'>placement</span><div class='grow' data-if='!rank_progress.placement'></div>)"
        R"(<span class='rank-progress-tier' data-if="rank_progress.next_rank != ''" data-attr-data-rank-color='rank_progress.next_color'>{{rank_progress.next_rank}}</span>)"
        R"(<span class='label' data-if="!rank_progress.placement && rank_progress.next_rank == ''">Top rank</span></div>)"
        R"(<div class='row rank-progress-bar' data-if='!rank_progress.placement'>)"
        R"(<span data-attr-class='rank_progress.lower.css_class' data-if="rank_progress.lower.value != ''">{{rank_progress.lower.value}}<span class='tooltip-bubble'>{{rank_progress.lower.tooltip}}</span></span>)"
        R"(<div class='rank-progress-track' data-if="rank_progress.position != ''" data-style-background-color='rank_progress.track_color'>)"
        R"(<div class='rank-progress-glow'></div>)"
        R"(<div class='rank-progress-clip'><div class='rank-progress-fill' data-style-width='rank_progress.position' data-style-background-color='rank_progress.rank_color'></div>)"
        R"(<div class='rank-progress-shine'></div></div>)"
        R"(<div class='rank-progress-marker' data-style-left='rank_progress.position'></div></div><div class='grow' data-if="rank_progress.position == ''"></div>)"
        R"(<span data-attr-class='rank_progress.upper.css_class' data-if="rank_progress.upper.value != ''">{{rank_progress.upper.value}}<span class='tooltip-bubble align-right'>{{rank_progress.upper.tooltip}}</span></span></div>)"
        R"(<div class='label rank-progress-note' data-if="rank_progress.note != ''">{{rank_progress.note}}</div></div>)";

    constexpr auto kPreviousGamesControlsRml =
        R"(<div class='label' data-if='previous_games.cards.size != 0'>{{previous_games.cards.size == 1 ? 'last game' : 'last ' + previous_games.cards.size + ' games'}}</div><button class='ghost compact previous-games-view-all' data-action='history-open'>View all</button>)";

    constexpr auto kPreviousGamesBodyRml =
        R"(<div class='muted label' data-if="previous_games.empty_text != ''">{{previous_games.empty_text}}</div>)"
        R"(<div class='match-row match-header' data-if='previous_games.cards.size != 0'><div class='match-mode'>PLAYLIST</div><div class='match-score'>RESULT</div>)"
        R"(<div class='match-mmr'>MMR</div><div class='match-time'>TIME</div></div>)"
        R"(<div class='previous-games-list' data-if='previous_games.cards.size != 0'>)"
        R"(<div data-for='card : previous_games.cards' data-attr-class='card.css_class' data-attr-data-action='card.action' data-attr-data-match-id='card.match_id' data-attr-data-match-guid='card.guid'>)"
        R"(<div class='match-mode'>{{card.playlist}}</div><div class='match-score'>{{card.score}}</div>)"
        R"(<div data-class-match-mmr='card.legacy.size == 0' data-if='card.legacy.size == 0'>{{card.rating}}</div>)"
        R"(<div data-for='legacy : card.legacy' data-attr-class="'match-mmr tooltip-host'">{{card.rating}}<span class='tooltip-bubble'>{{legacy_rating_tooltip}}</span></div>)"
        R"(<div class='match-time'>{{card.time}}</div>)"
        R"(<div class='row match-review-line' data-if="card.last_score != ''"><span class='grow'>{{card.last_score}}</span><span class='match-review-action'>Review</span></div></div></div>)"
        R"(<div class='previous-games-footer'><div>Current session: <span class='win'>W:<span data-roll='session_wins'>{{session_wins}}</span></span> <span class='loss'>L:<span data-roll='session_losses'>{{session_losses}}</span></span></div>)"
        R"(<div class='dim'>Stored locally</div></div>)";

    constexpr auto kStreaksStatsRml =
        R"(<div class='label' data-if="streaks_stats.current == ''">No streak history available.</div>)"
        R"(<div class='metric-list glance-metrics' data-if="streaks_stats.current != ''"><div class='metric-row'><div class='metric-label'>Current streak</div>)"
        R"(<div class='metric-value mono' data-class-win='streaks_stats.current_tone == 1' data-class-loss='streaks_stats.current_tone == -1'>{{streaks_stats.current}}</div></div>)"
        R"(<div class='metric-row'><div class='metric-label'>Longest win</div><div class='metric-value mono'>{{streaks_stats.longest_win}}</div></div>)"
        R"(<div data-if='streaks_stats.show_longest_loss' data-class-metric-row='streaks_stats.show_longest_loss'>)"
        R"(<div class='metric-label'>Longest loss</div><div class='metric-value mono' data-class-loss='streaks_stats.longest_loss > 0'>{{streaks_stats.longest_loss}}</div></div></div>)";
}

std::string RmlUiController::RenderDashboardControls(DashboardLayout::WidgetId id) const {
    const auto controls = [](const char* label, const std::string& content) {
        return std::string("<div class='row widget-controls'><span class='label'>") + label + "</span>" + content + "</div>";
    };

    switch (id) {
    case DashboardLayout::WidgetId::LiveRoster:
        return controls("Show MMR for", SelectControl("mmr_category", MmrCategoryOptions(true, m_config.show_extra_playlists),
                                                      MmrCategoryToString(m_state ? m_state->ui.rosterMmrCategory : MmrCategory::Best),
                                                      "compact-select", false, "roster.category"));
    case DashboardLayout::WidgetId::MmrGraph:
        return controls("{{mmr_graph.mode}}", SelectControl("graph_playlist", MmrCategoryOptions(false, m_config.show_extra_playlists),
                                                            MmrCategoryToString(m_state ? m_state->ui.graphMmrCategory : MmrCategory::TwoVTwo),
                                                            "compact-select graph-select", false, "mmr_graph.category") +
                                                  RenderGraphPanControls());
    case DashboardLayout::WidgetId::GamemodeBreakdown:
        return controls("Scope", SelectControl("gamemode_breakdown_scope", GamemodeScopeOptions(),
                                               GamemodeScopeValue(m_config), "compact-select", false, "gamemodes.scope"));
    case DashboardLayout::WidgetId::PreviousGames:
        return std::string("<div class='grow'></div>") + kPreviousGamesControlsRml;
    default:
        return {};
    }
}

std::string RmlUiController::RenderWidget(DashboardLayout::WidgetId id, bool dashboard) {
    switch (id) {
    case DashboardLayout::WidgetId::LiveRoster: {
        std::ostringstream html;
        if (!dashboard) {
            html << R"(<div class='roster-header row gap-xs'><div class='card-title grow'>{{roster_arena}}</div>)"
                    R"(<img class='playlist-icon' data-if="roster.playlist_icon != ''" data-attr-src='roster.playlist_icon'/>)"
                    R"(<span class='label'>{{roster.category_label}}</span></div>)";
        }
        if (!dashboard) html << RankSourceHintRml(false);
        html << kRosterTeamsRml;
        if (dashboard) html << "<div class='label' data-if='team.players.size != 0'>MMR</div>";
        html << kRosterPlayerRml
             << R"(<span class='player-streak tooltip-host' data-if='player.streak != 0' data-class-win='player.streak > 0' data-class-loss='player.streak < 0'>{{player.streak_label}})"
                R"(<span class='tooltip-bubble'>{{player.streak > 0 ? 'Win streak' : 'Loss streak'}} in {{roster.streak_playlist}}</span></span>)"
             << R"(<div class='player-flags' data-if='player.self || player.first_encounter'><span class='badge accent' data-if='player.self'>YOU</span>)"
                R"(<span class='badge' data-if='player.first_encounter'>NEW</span></div></div>)"
                R"(<div class='player-meta'><span class='label roster-tier' data-if="player.rank_icon == '' && player.rank_tip != '' && roster.category != 'casual'" data-attr-data-rank-color='player.rank_color'>{{player.rank_tip}}</span>)"
             << kPlatformAndScoutRml << kPlayerStatsRml
             << R"(</div></div><div class='player-records' data-if="player.with_record != '' || player.against_record != ''">)"
             << kEncountersRml << "</div>"
             << R"(<div class='mono value chip-mmr' data-if="player.rank_label != ''" data-class-named-rank="player.rank_icon == '' && player.rank_tip == ''" data-attr-data-rank-color='player.rank_color'>{{player.rank_label}})"
                R"(<div class='label rank-source' style='font-family:Inter;font-size:10dp;white-space:normal;overflow-wrap:break-word;' data-if="player.rank_source != ''">{{player.rank_source}}</div></div>)"
             << "</div></div></div>";
        return html.str();
    }
    case DashboardLayout::WidgetId::LiveMatchStats:
        return RenderLiveMatchStats();
    case DashboardLayout::WidgetId::SessionStats:
        return RenderSessionStats(true, true);
    case DashboardLayout::WidgetId::MmrGraph: {
        if (dashboard && m_telemetry) m_telemetry->RecordMilestone(TelemetryManager::Milestone::MmrGraphView);
        if (!dashboard) return RenderMmrGraph(GraphSurface::Overlay);
        return RenderMmrGraph(GraphSurface::Dashboard) + "<div class='graph-resize-handle' data-class-has-range='mmr_graph.pan.size != 0' data-action='graph-resize' "
                                                         "title='Drag to resize the graph'><div class='graph-resize-grip'></div></div>";
    }
    case DashboardLayout::WidgetId::StreaksStats:
        return kStreaksStatsRml;
    case DashboardLayout::WidgetId::GamemodeBreakdown:
        return "<div class='col gamemode-breakdown'>"
               "<div class='row gamemode-header' data-if='gamemodes.rows.size != 0'><span class='label grow'>Playlist</span>"
               "<span class='label'>W-L</span><span class='label right' style='width:70dp'>Win rate</span>"
               "<span class='label right' style='width:58dp'>Games</span></div>"
               "<div class='row' data-for='mode : gamemodes.rows'>"
               "<div class='grow value'>{{mode.mode}}</div><span class='mono'>{{mode.wins}}-{{mode.losses}}</span>"
               "<span class='label' style='width:70dp;text-align:right'>{{mode.percent}}</span>"
               "<span class='label' style='width:58dp;text-align:right'>{{mode.total}}</span></div>"
               "<div class='muted' data-if='gamemodes.rows.size == 0'>No gamemodes selected.</div></div>";
    case DashboardLayout::WidgetId::LobbyRanks: {
        if (dashboard) return kLobbyRanksRml;
        // Roster and lobby can appear independently as the overlay visibility keys change.
        const auto& containers = m_config.overlay_layout.containers;
        for (size_t i = 0; i < containers.size(); ++i) {
            const auto& widgets = containers[i].widgets;
            const auto roster = std::find(widgets.begin(), widgets.end(), DashboardLayout::WidgetId::LiveRoster);
            if (roster != widgets.end()) {
                const auto visible = "overlay_cards[" + std::to_string(i) + "].widgets[" + std::to_string(roster - widgets.begin()) + "].visible";
                return RankSourceHintRml(false, visible) + kLobbyRanksRml;
            }
        }
        return RankSourceHintRml(false) + kLobbyRanksRml;
    }
    case DashboardLayout::WidgetId::DemoTracker:
        return RenderDemoTracker();
    case DashboardLayout::WidgetId::PreviousGames:
        if (dashboard) return kPreviousGamesBodyRml;
        return std::string("<div class='row previous-games-header'><div class='card-title grow'>{{previous_games.heading}}</div>") +
               kPreviousGamesControlsRml + "</div>" + kPreviousGamesBodyRml;
    case DashboardLayout::WidgetId::RankProgress:
        if (dashboard)
            return std::string(R"(<div class='label' data-if='!rank_progress.available'>{{rank_progress.empty_text}}</div>)") + kRankProgressRml;
        return std::string("<div class='roster-rank-progress' data-if='rank_progress.available'>") + kRankProgressRml + "</div>";
    case DashboardLayout::WidgetId::Tournaments: {
        static const Tournaments::ScheduleSnapshot empty;
        const auto snapshot = m_tournamentService ? m_tournamentService->Snapshot() : nullptr;
        return TournamentUi::RenderWidget(snapshot ? *snapshot : empty, static_cast<int64_t>(std::time(nullptr)),
                                          dashboard ? m_telemetry.get() : nullptr);
    }
    }
    return {};
}

bool RmlUiController::OverlayWidgetEnabled(DashboardLayout::WidgetId widget) const {
    return WidgetSettings::Enabled(m_config, widget, false) &&
           (widget != DashboardLayout::WidgetId::Tournaments || (m_accountClient && m_accountClient->IsSignedIn()));
}

bool RmlUiController::UpdateOverlayCard(OverlayCardView& card, const OverlayLayout::ContainerConfig& container,
                                        const OverlayLayout::VisibilityState& state, int64_t nowMs, bool force) {
    using Id = DashboardLayout::WidgetId;
    const bool settingsOpen = m_state && m_state->ui.showMenu;
    const bool expanded = m_state && m_state->ui.h2hExpanded;
    const auto isVisible = [&](Id widget) {
        if (!OverlayWidgetEnabled(widget)) return false;
        if (state.editMode || settingsOpen) return true;

        const auto vis = OverlayLayout::GetWidgetVisibility(m_config.overlay_layout, widget);
        if (!OverlayLayout::IsVisibilityActive(vis, state, nowMs)) return false;
        if (vis.mode != OverlayLayout::Visibility::KeyHeld) return true;
        const auto page = LayoutPresets::PageFor(m_config, widget);
        return page == LayoutPresets::OverlayPage::Both || expanded == (page == LayoutPresets::OverlayPage::Details);
    };

    const size_t size = container.widgets.size();
    if (!force && card.visible && card.widgets.size() == size && m_context && m_context->IsThemeActive("motion") &&
        std::ranges::none_of(container.widgets, isVisible)) {
        if (!card.leaving) {
            card.leaving = true;
            card.leaveAtMs = nowMs + 80;
            return true;
        }
        if (nowMs < card.leaveAtMs) return false;
    }
    card.widgets.resize(size);
    bool changed = std::exchange(card.leaving, false) || force;
    size_t count = 0;
    size_t first = size;
    size_t previous = size;
    size_t footer = size;
    for (size_t i = 0; i < size; ++i) {
        const Id widget = container.widgets[i];
        const bool visible = isVisible(widget);
        if (visible && (force || !card.widgets[i].visible) && m_context && m_telemetry) {
            using Milestone = TelemetryManager::Milestone;
            if (widget == Id::MmrGraph) {
                m_telemetry->RecordMilestone(Milestone::MmrGraphView);
            } else if (widget == Id::Tournaments && m_tournamentService && !m_telemetry->HasMilestone(Milestone::TournamentsView)) {
                using Tournaments::ScheduleStatus;
                const auto schedule = m_tournamentService->Snapshot();
                if ((schedule->status == ScheduleStatus::Ready || schedule->status == ScheduleStatus::Loading) &&
                    Tournaments::NextEvent(schedule->slots, static_cast<int64_t>(std::time(nullptr)), false))
                    m_telemetry->RecordMilestone(Milestone::TournamentsView);
            }
        }
        if (card.widgets[i].visible != visible) {
            card.widgets[i].visible = visible;
            changed = true;
        }
        if (!visible) continue;
        if (count++ == 0) first = i;
        if (widget == Id::LiveRoster ||
            (!state.editMode && widget == Id::RankProgress && previous != size && container.widgets[previous] == Id::LiveRoster) ||
            (!state.editMode && !settingsOpen && footer == size && widget == Id::LiveMatchStats &&
             LayoutPresets::PageFor(m_config, widget) == LayoutPresets::OverlayPage::Details))
            footer = i;
        previous = i;
    }
    if (!changed) return false;

    card.visible = count != 0;
    card.multiple = count > 1;
    for (size_t i = 0; i < size; ++i) {
        card.widgets[i].first = i == first;
        card.widgets[i].roster_footer = i == footer;
    }
    if (!card.visible) return true;

    OverlayLayout::ContainerConfig visibleContainer;
    visibleContainer.w = container.w;
    visibleContainer.h = container.h;
    const bool autoFit = LayoutPresets::AutoFit(m_config, container);
    if (autoFit && !state.editMode) {
        visibleContainer.w *= SanitizedScale(m_dpiScale);
        if (container.id == "main_stack") visibleContainer.w = OverlayWidgetDefaultSize(Id::LiveRoster, m_dpiScale).first;
    }
    auto& widgets = visibleContainer.widgets;
    widgets.reserve(count);
    for (size_t i = 0; i < size; ++i)
        if (card.widgets[i].visible) widgets.push_back(container.widgets[i]);
    const auto [minW, minH] = OverlayContainerMinSize(visibleContainer, m_dpiScale, &m_config);
    const auto [w, h] = OverlayContainerSize(visibleContainer, m_dpiScale, &m_config);
    const auto lobby = DashboardLayout::WidgetId::LobbyRanks;
    const bool scaledLobby = m_config.CardTextPercent(lobby) > 100 &&
                             std::find(widgets.begin(), widgets.end(), lobby) != widgets.end();

    const float dpi = SanitizedScale(m_dpiScale);
    const float rmlScale = dpi * SanitizedUiScale(m_config.ui_scale);

    // Repair legacy undersized cards at baseline DPI. Moving to a denser display
    // must not permanently enlarge the user's saved dimensions.
    const float minWStored = minW / rmlScale;
    const float minHStored = minH / rmlScale;
    const bool clampStoredWidth = !scaledLobby && container.w > 1.0f && container.w < minWStored;
    const bool clampStoredHeight = container.h > 1.0f && container.h < minHStored;
    if ((clampStoredWidth || clampStoredHeight) && !autoFit && !container.userPositioned &&
        LayoutPresets::Active(m_config, false) == LayoutPresets::Mode::Custom) {
        const std::string containerId = container.id;
        Config::Update([containerId, clampStoredWidth, clampStoredHeight, minWStored, minHStored](ConfigData& c) {
            for (auto& stored : c.overlay_layout.containers) {
                if (stored.id != containerId) continue;
                if (clampStoredWidth) stored.w = minWStored;
                if (clampStoredHeight) stored.h = minHStored;
                break;
            }
        },
                       true);
    }

    // Changing the app text size rescales every card, so a position saved at one
    // scale can push the card past the screen edge at another. Keep the whole
    // card on screen horizontally, and at least its minimum height vertically -
    // cards auto-size their height during play, so clamping against the (taller)
    // edit-mode height would shove them up for no reason.
    auto [x, y] = OverlayPosition(container, static_cast<float>(m_width), static_cast<float>(m_height), w, dpi, m_config);
    const float right = std::max(0.0f, m_width - w);
    x = container.alignRight ? right : std::clamp(x, 0.0f, right);
    y = std::clamp(y, 0.0f, std::max(0.0f, m_height - std::min(h, minH)));
    const auto toDp = [rmlScale](float pixels) {
        std::ostringstream css;
        css << pixels / std::max(rmlScale, 0.5f) << "dp";
        return std::move(css).str();
    };
    card.left = toDp(x);
    card.top = toDp(y);
    card.width = toDp(w);
    return true;
}

void RmlUiController::RefreshOverlayCards(const OverlayLayout::VisibilityState& visibility, int64_t nowMs, bool force) {
    const auto& containers = m_config.overlay_layout.containers;
    auto& cards = m_liveModel.OverlayCards();
    cards.resize(containers.size());
    bool changed = false;
    for (size_t i = 0; i < containers.size(); ++i)
        changed |= UpdateOverlayCard(cards[i], containers[i], visibility, nowMs, force);
    if (changed) {
        m_liveModel.DirtyOverlayCards();
        m_pointerReplayPending |= !force;
        m_renderDirty = true;
    }
    if (m_liveModel.SetOverlayExpanded(m_state && m_state->ui.h2hExpanded)) m_renderDirty = true;
}

bool RmlUiController::FitOverlayCards() {
    if (m_config.second_monitor_mode || m_onboarding.IsVisible()) return false;
    auto* root = Root("overlay-root");
    if (!root) return false;
    if (m_state && m_state->ui.dashboardLayoutEditMode) {
        auto* warning = Root("overlay-hud-warning");
        if (!warning) return false;
        std::string covered;
        for (const auto& guide : kHudGuides) {
            for (auto* card = root->GetFirstChild(); card; card = card->GetNextSibling()) {
                if (!card->IsClassSet("overlay-card") || !card->IsVisible()) continue;
                const float x = card->GetAbsoluteLeft(), y = card->GetAbsoluteTop();
                if (x >= (guide.left + guide.width) * m_width / 100.f || x + card->GetOffsetWidth() <= guide.left * m_width / 100.f ||
                    y >= (guide.top + guide.height) * m_height / 100.f || y + card->GetOffsetHeight() <= guide.top * m_height / 100.f)
                    continue;
                covered += covered.empty() ? "Overlaps: " : ", ";
                covered += guide.label;
                break;
            }
        }
        auto* text = dynamic_cast<Rml::ElementText*>(warning->GetFirstChild());
        const std::string label = covered.empty() ? "Game areas clear" : std::move(covered);
        if (text && text->GetText() == label) return false;
        SetElementText(warning, label);
        return true;
    }
    if (m_layoutDrag.m_drag.kind != DragKind::None) return false;

    // Measure the unscaled content, never the box fitted on the previous frame.
    // Each edge has its own budget so a long history can't shrink the roster.
    const float gap = std::max(1.f, std::floor(m_height / 80.f));
    const float width = std::max(1.f, kCar.left * m_width / 100.f - 2 * gap);
    struct Rail {
        float y, bottom;
        float height = 0, widest = 0, scale = 1;
        int count = 0;
    };
    Rail left{(kChat.top + kChat.height) * m_height / 100.f + gap, m_height - gap};
    Rail right{gap, kBoost.top * m_height / 100.f - gap};
    for (auto* card = root->GetFirstChild(); card; card = card->GetNextSibling()) {
        if (!card->IsClassSet("overlay-fit") || !card->IsVisible()) continue;
        auto& rail = card->IsClassSet("overlay-right") ? right : left;
        auto* content = card->GetFirstChild();
        rail.height += content->GetOffsetHeight();
        rail.widest = std::max(rail.widest, content->GetOffsetWidth());
        ++rail.count;
    }
    for (auto* rail : {&left, &right}) {
        if (rail->height <= 0 || rail->widest <= 0) continue;
        const float available = std::max(1.f, rail->bottom - rail->y - gap * (rail->count - 1));
        rail->scale = std::min({1.f, width / rail->widest, available / rail->height});
    }
    bool changed = false;
    for (auto* card = root->GetFirstChild(); card; card = card->GetNextSibling()) {
        if (!card->IsClassSet("overlay-fit") || !card->IsVisible()) continue;
        auto* content = card->GetFirstChild();
        const bool onRight = card->IsClassSet("overlay-right");
        auto& rail = onRight ? right : left;
        const float scale = rail.scale;
        const float w = std::round(content->GetOffsetWidth() * scale);
        const float h = std::round(content->GetOffsetHeight() * scale);
        const auto place = [&](Rml::PropertyId property, float current, float target) {
            if (std::abs(current - target) < 0.5f) return;
            card->SetProperty(property, {target, Rml::Unit::PX});
            changed = true;
        };
        place(Rml::PropertyId::Left, card->GetAbsoluteLeft(), onRight ? m_width - gap - w : gap);
        place(Rml::PropertyId::Top, card->GetAbsoluteTop(), std::round(rail.y));
        place(Rml::PropertyId::Width, card->GetOffsetWidth(), w);
        place(Rml::PropertyId::Height, card->GetOffsetHeight(), h);
        if (content->GetAttribute<float>("data-scale", 1.f) != scale) {
            content->SetAttribute("data-scale", scale);
            content->SetProperty(Rml::PropertyId::Transform, Rml::Transform::MakeProperty({Rml::Transforms::Scale2D(scale, scale)}));
            changed = true;
        }
        rail.y += h + gap;
    }
    return changed;
}

std::string RmlUiController::RenderOverlayContainer(const OverlayLayout::ContainerConfig& container, bool editMode,
                                                    size_t index, const OverlayCardView& card) {
    using Id = DashboardLayout::WidgetId;
    const auto enabled = [&](Id widget) { return OverlayWidgetEnabled(widget); };
    const auto enabledCount = std::count_if(container.widgets.begin(), container.widgets.end(), enabled);
    if (enabledCount == 0) return {};

    const bool settingsOpen = m_state && m_state->ui.showMenu;
    const std::string binding = "overlay_cards[" + std::to_string(index) + "]";
    const bool containsRoster = std::find(container.widgets.begin(), container.widgets.end(), Id::LiveRoster) != container.widgets.end();
    const bool fit = !editMode && LayoutPresets::AutoFit(m_config, container);

    std::ostringstream out;
    out << "<div class='card overlay-card";
    if (fit) {
        out << " overlay-fit";
        if (containsRoster || container.id == "lobby_ranks") out << " overlay-right";
    }
    if (settingsOpen || editMode) out << " interactive";
    if (editMode) out << " overlay-edit";
    out << "' data-container='" << Escape(container.id) << "'";
    if (settingsOpen || editMode) out << " data-action='overlay-drag'";
    if (!editMode)
        out << " data-class-overlay-concealed='!" << binding << ".visible' data-class-overlay-leaving='" << binding << ".leaving'";
    out << " data-if='" << binding << ".visible'";
    if (fit) {
        // RmlUi defaults to inline. FitOverlayCards needs one box spanning the full widget stack.
        out << " style='min-width:0;padding:0;border-width:0;left:" << card.left << ";top:" << card.top << ";width:" << card.width << ";'>"
            << "<div style='display:block;padding:8dp 10dp;transform-origin:left top;width:" << card.width << ";' data-style-width='" << binding << ".width'>";
    } else {
        out << " style='left:" << card.left << (container.alignBottom ? ";bottom:0dp" : ";top:" + card.top) << ";width:" << card.width << ";'"
            << " data-style-left='" << binding << ".left'";
        if (!container.alignBottom) out << " data-style-top='" << binding << ".top'";
        out << " data-style-width='" << binding << ".width'>";
    }
    for (size_t i = 0; i < container.widgets.size(); ++i) {
        const Id widget = container.widgets[i];
        if (!enabled(widget)) continue;
        const std::string widgetBinding = binding + ".widgets[" + std::to_string(i) + "]";
        out << "<div class='card-text-" << m_config.CardTextPercent(widget) << "' data-if='" << widgetBinding << ".visible'>";
        const bool standaloneTitle = widget == Id::SessionStats || widget == Id::StreaksStats || widget == Id::GamemodeBreakdown || widget == Id::LobbyRanks;
        const bool handle = editMode && enabledCount > 1;
        if (handle || standaloneTitle || (widget == Id::DemoTracker && enabledCount > 1)) {
            out << "<div class='" << (handle ? "row overlay-widget-title overlay-widget-handle" : "overlay-widget-title") << "'";
            if (handle) {
                out << " data-action='overlay-widget-drag' data-container='" << Escape(container.id)
                    << "' data-widget='" << WidgetDomId(widget) << "'";
            }
            if (handle || !standaloneTitle) out << " data-if='" << binding << ".multiple'";
            out << " data-style-margin-top=\"" << widgetBinding << ".first ? '0dp' : '8dp'\">";
            if (handle) out << "<span class='grow'>";
            out << Escape(DashboardLayout::GetWidgetDisplayName(widget));
            if (handle) out << "</span><span class='undock-hint'>Undock</span>";
            out << "</div>";
        }
        out << "<div class='live-widget' data-live-widget='" << WidgetDomId(widget)
            << "' data-live-surface='overlay'>" << RenderWidget(widget, false) << "</div>";
        out << "</div>";
        if (widget == Id::LiveRoster || (!editMode && containsRoster && (widget == Id::RankProgress || widget == Id::LiveMatchStats)))
            out << "<div class='card-text-" << m_config.CardTextPercent(Id::LiveRoster)
                << "' data-if='" << widgetBinding << ".roster_footer'>" << RenderRosterFooter() << "</div>";
    }
    if (fit) out << "</div>";
    if (editMode) out << "<div class='overlay-resize' data-action='overlay-resize' data-container='" << Escape(container.id) << "'></div>";
    out << "</div>";
    return out.str();
}

std::string RmlUiController::RenderRosterFooter() const {
    std::string hints;
    const auto hint = [&](int key, std::string_view label) {
        if (key <= 0) return;
        hints += "<span><b>" + Escape(GetKeyDisplayName(key)) + "</b> ";
        hints.append(label).append("</span>");
    };
    hint(m_config.key_cycle, "Cycle MMR");
    const bool pages = LayoutPresets::PageFor(m_config, DashboardLayout::WidgetId::LiveRoster) == LayoutPresets::OverlayPage::Roster;
    if (pages || LayoutPresets::PageFor(m_config, DashboardLayout::WidgetId::LiveMatchStats) == LayoutPresets::OverlayPage::Details) {
        const auto* toggle = pages ? "{{overlay_expanded ? 'Roster' : 'Details'}}" : "{{overlay_expanded ? 'Hide stats' : 'Match stats'}}";
        if (m_config.key_expand > 0) {
            hint(m_config.key_expand, toggle);
        } else {
            const auto hold = GamepadBindName(m_config.gamepad_overlay, m_config.gamepad_overlay_raw, m_config.gamepad_overlay_raw_button);
            const auto button = GamepadBindName(m_config.gamepad_expand, m_config.gamepad_expand_raw, m_config.gamepad_expand_raw_button);
            if (hold != "None" && button != "None")
                hints += "<span><b>" + Escape(hold + " + " + button) + "</b> " + toggle + "</span>";
        }
    }
    hint(m_config.key_session, "Session");
    return hints.empty() ? "" : "<div class='roster-footer'>" + hints + "</div>";
}

std::string RmlUiController::RenderOverlayToolbox(bool editMode) {
    if (!editMode || !m_config.overlay_layout.toolboxOpen) return {};
    std::ostringstream out;

    std::set<DashboardLayout::WidgetId> present;
    for (const auto& c : m_config.overlay_layout.containers)
        for (auto w : c.widgets)
            present.insert(w);
    out << "<div class='card overlay-toolbox'><div class='row'><div class='card-title grow'>Overlay cards</div>"
        << "<button class='ghost compact' data-action='overlay-close-toolbox'>Close</button></div>"
        << "<div class='label'>Drag a new card into place or click Add to center it.</div>"
        << "<div class='row gap-sm' style='margin-top:8dp'>" << Button("reset-overlay", "Reset layout", "ghost") << "</div>"
        << "<div class='col gap-xs' style='margin-top:8dp'>";
    const std::array<DashboardLayout::WidgetId, 11> all = {DashboardLayout::WidgetId::LiveRoster, DashboardLayout::WidgetId::LiveMatchStats, DashboardLayout::WidgetId::SessionStats, DashboardLayout::WidgetId::RankProgress, DashboardLayout::WidgetId::MmrGraph, DashboardLayout::WidgetId::StreaksStats, DashboardLayout::WidgetId::GamemodeBreakdown, DashboardLayout::WidgetId::LobbyRanks, DashboardLayout::WidgetId::DemoTracker, DashboardLayout::WidgetId::PreviousGames, DashboardLayout::WidgetId::Tournaments};
    const bool signedIn = m_accountClient && m_accountClient->IsSignedIn();
    for (auto w : all) {
        if (LayoutPresets::HidesWidget(m_config, w, false)) continue;
        const bool active = present.count(w) != 0;
        const bool locked = w == DashboardLayout::WidgetId::Tournaments && !signedIn;
        const bool addable = !active && !locked;
        out << "<div class='row" << (addable ? " toolbox-draggable" : "") << "'";
        if (addable) out << " data-action='overlay-toolbox-drag' data-widget='" << WidgetDomId(w) << "'";
        out << "><div class='grow'>" << Escape(DashboardLayout::GetWidgetDisplayName(w)) << "</div>";
        if (locked)
            out << "<span class='label'>Sign in first</span>";
        else if (active) {
            const bool shown = WidgetSettings::Enabled(m_config, w, false);
            out << "<button class='compact ghost' data-action='" << (shown ? "preview-hide" : "preview-restore")
                << "' data-card='" << WidgetDomId(w) << "'>" << (shown ? "Hide" : "Show") << "</button>";
        } else
            out << "<button class='compact ghost' data-action='overlay-add-widget' data-widget='" << WidgetDomId(w) << "'>Add</button>";
        out << "</div>";
    }
    out << "</div></div>";
    return out.str();
}

int64_t RmlUiController::MatchSummaryEndMs(int64_t nowMs) {
    if (!m_showMatchSummary) return 0;
    const int64_t deadline = m_snap.live->matchSummaryStartMs + MatchSummaryDurationMs(m_config);
    if (nowMs < deadline) return deadline;
    m_showMatchSummary = false;
    return 0;
}

namespace {
    // Result, then score, then stats, all within half a second.
    void RevealSummary(Rml::Element& card) {
        using Rml::Transforms::Scale2D;
        if (!UiMotion::Full(card.GetContext())) return;
        auto* head = card.QuerySelector(".summary-result");
        auto* result = head->GetFirstChild();
        auto* score = head->GetLastChild();
        UiMotion::Fade(*result, 0.f, 0.10f, 0.05f);
        if (result->IsClassSet("win"))
            UiMotion::Sequence(*result, Rml::PropertyId::Transform, Rml::Transform::MakeProperty({Scale2D(1.35f, 1.35f)}),
                               {{Rml::Transform::MakeProperty({Scale2D(1.f, 1.f)}), 0.20f, Rml::Tween(Rml::Tween::Cubic, Rml::Tween::Out)}}, 0.05f);
        else
            UiMotion::Slide(*result, 0.f, 4.f, 0.16f, 0.05f);
        UiMotion::Fade(*score, 0.f, 0.12f, 0.15f);
        UiMotion::Slide(*score, 6.f, 0.f, 0.18f, 0.15f);
        Rml::ElementList stats;
        card.QuerySelectorAll(stats, ".stat-section-title, .stat-cell");
        const float step = 0.13f / static_cast<float>(std::max<size_t>(stats.size(), 1));
        float delay = 0.22f;
        for (auto* stat : stats) {
            UiMotion::Fade(*stat, 0.f, 0.12f, delay);
            UiMotion::Slide(*stat, 0.f, 4.f, 0.14f, delay);
            delay += step;
        }
    }
}

Flourish::Kind RmlUiController::TakeFlourish() {
    using Flourish::Kind;
    const auto& live = *m_snap.live;
    if (live.lastMatchWasVoid || !UiMotion::Full(m_context)) return Kind::None;
    const time_t now = std::time(nullptr);
    tm local{};
    char today[16]{};
    if (localtime_s(&local, &now) != 0 || !std::strftime(today, sizeof(today), "%Y-%m-%d", &local)) return Kind::None;
    const int team = live.matchSummaryMyTeam;
    const auto kind = Flourish::Pick({.guid = live.matchGuid,
                                      .crossbarsSelf = live.currentMatch.crossbarsSelf,
                                      .won = (team == 0 || team == 1) && team == live.matchSummaryWinnerTeam,
                                      .dashboard = m_config.second_monitor_mode},
                                     today, m_config.flourish_last_day);
    if (kind == Kind::None) return kind;
    m_config.flourish_last_day = today;
    Config::Update([day = std::string(today)](ConfigData& c) { c.flourish_last_day = day; }, false);
    Config::RequestSave();
    return kind;
}

void RmlUiController::ObserveDashboardMatchEnd(bool recent) {
    if (!m_config.second_monitor_mode || m_arrivedSummarySequence == m_lastSummarySequence) return;
    m_arrivedSummarySequence = m_lastSummarySequence;
    const bool covered = m_onboarding.IsVisible() || !m_state || m_state->ui.showMenu || m_state->ui.dashboardLayoutEditMode ||
                         std::ranges::any_of(ModalDocuments(), &ModalDocument::IsVisible) || (m_hwnd && IsIconic(m_hwnd));
    if (!recent || covered) return;
    m_flourish = TakeFlourish();
    if (m_flourish != Flourish::Kind::None) m_renderDirty = true;
}

void RmlUiController::ClickLogo() {
    constexpr int kClicks = 7;
    constexpr int64_t kMaxGapMs = 600;
    const int64_t now = SteadyNowMs();
    m_logoClicks = now - m_lastLogoClickMs <= kMaxGapMs ? m_logoClicks + 1 : 1;
    m_lastLogoClickMs = now;
    if (m_logoClicks < kClicks) return;
    m_logoClicks = 0;
    if (m_flourishEnd > 0 || !UiMotion::Full(m_context)) return;
    m_flourish = Flourish::Kind::Launch;
    m_renderDirty = true;
}

bool RmlUiController::PlayFlourish(double elapsed) {
    const auto kind = std::exchange(m_flourish, Flourish::Kind::None);
    if (kind == Flourish::Kind::None) return false;
    const bool dashboard = m_config.second_monitor_mode;
    auto* layer = dashboard ? Root("dashboard-root")->QuerySelector(".dashboard-shell") : Root("overlay-root");
    if (!layer) return false;
    float seconds = 0.f;
    if (kind == Flourish::Kind::Launch) {
        auto* logo = layer->QuerySelector(".dashboard-topbar .brand-logo");
        if (!logo || !logo->IsVisible(true)) return false;
        seconds = Flourish::Launch(*layer, *logo);
    } else {
        auto* card = dashboard ? Flourish::LandingCard(*layer) : Root("summary-slot")->GetFirstChild();
        if (!card) return false;
        seconds = Flourish::Bounce(*layer, *card, !dashboard);
    }
    m_flourishEnd = elapsed + seconds;
    return true;
}

void RmlUiController::RefreshMatchSummary() {
    auto* slot = Root("summary-slot");
    if (!slot) return;
    uint64_t key = 0;
    if (m_config.show_match_summary && MatchSummaryEndMs(SteadyNowMs()) != 0) {
        key = kFnvOffset;
        HashAppend(key, m_lastSummarySequence);
        if (m_state) HashAppend(key, m_state->status->replayUploadVersion.load(std::memory_order_relaxed));
    }
    if (key == m_summaryKey) return;
    m_summaryKey = key;
    if (key) {
        // Redrawing the same summary must not replay its entrance.
        const bool arriving = m_arrivedSummarySequence != m_lastSummarySequence;
        if (arriving) m_flourish = TakeFlourish();
        slot->SetClass("summary-arriving", arriving && m_flourish == Flourish::Kind::None);
        m_arrivedSummarySequence = m_lastSummarySequence;
        SetElementRml(slot, RenderMatchSummary(), true);
        if (arriving) RevealSummary(*slot->GetFirstChild());
    } else {
        slot->SetClass("summary-arriving", false);
        auto* card = slot->GetFirstChild();
        if (!card || !m_cardExit.Start(*card)) SetElementRml(slot, "", true);
        m_renderDirty = true;
    }
}

void RmlUiController::RefreshSessionView() {
    const bool shown = m_state && m_state->ui.showSessionView;
    const bool graph = shown && m_state->ui.showGraphView;
    if (m_sessionViewShown == shown && m_sessionViewGraph == graph) return;

    auto* slot = Root("session-slot");
    if (!slot) return;
    // Hiding the graph view also resets it. Keep it on screen until the card has faded out.
    const bool fading = !shown && slot->IsVisible() && m_context->IsThemeActive("motion");
    if (fading && !m_sessionViewShown) return;
    if (m_sessionViewGraph != graph && !fading) {
        SetElementRml(slot, RenderSessionView());
        m_sessionViewGraph = graph;
    }
    slot->SetClass("session-hidden", !shown);
    m_sessionViewShown = shown;
    m_pointerReplayPending = true;
    m_renderDirty = true;
}

void RmlUiController::RebuildOverlay() {
    if (m_onboarding.IsVisible() || m_config.second_monitor_mode) return;
    std::ostringstream out;
    if (m_config.show_running_indicator) out << "<div class='running-indicator'><span class='win'>●</span> OmniStats</div>";

    out << "<div id='summary-slot'></div>";
    const bool editMode = m_state && m_state->ui.dashboardLayoutEditMode;
    const int64_t nowMs = SteadyNowMs();
    if (editMode) {
        for (const auto& guide : kHudGuides)
            out << "<div class='hud-guide card' style='position:absolute;pointer-events:none;text-align:center;opacity:0.7;left:"
                << guide.left << "%;top:" << guide.top << "%;width:" << guide.width << "%;height:" << guide.height << "%;'>"
                << guide.label << "</div>";
    }
    RefreshOverlayCards(OverlayLayout::SnapshotVisibilityState(*m_snap.live, m_state && m_state->ui.showOverlay, editMode), nowMs, true);
    const auto& containers = m_config.overlay_layout.containers;
    const auto& cards = m_liveModel.OverlayCards();
    for (size_t i = 0; i < containers.size(); ++i)
        out << RenderOverlayContainer(containers[i], editMode, i, cards[i]);

    m_sessionViewShown = m_state && m_state->ui.showSessionView;
    m_sessionViewGraph = m_sessionViewShown && m_state->ui.showGraphView;
    out << "<div id='session-slot'" << (m_sessionViewShown ? "" : " class='session-hidden'") << ">" << RenderSessionView() << "</div>";
    out << RenderOverlayToolbox(editMode);
    if (editMode) {
        out << "<div id='overlay-snap-x' class='overlay-snap-guide vertical'></div>"
            << "<div id='overlay-snap-y' class='overlay-snap-guide horizontal'></div>"
            << "<div id='overlay-dock-indicator' class='overlay-dock-guide'></div>"
            << "<div class='layout-position-toolbar card row wrap' style='max-width:95%;'><span id='overlay-hud-warning'></span>"
            << "<span class='label'>Drag to snap. Shift + drag to dock.</span>"
            << Button("overlay-toggle-toolbox", "Cards", "ghost compact")
            << Button("finish-position", "Done", "primary compact") << "</div>";
    }
    SetRootRml("overlay-root", out.str());

    m_summaryKey = 0;
    RefreshMatchSummary();
}

void RmlUiController::RebuildDashboard() {
    if (m_onboarding.IsVisible() || !m_config.second_monitor_mode) return;
    RefreshMmrGraph();
    const bool editMode = m_state && m_state->ui.dashboardLayoutEditMode;
    DashboardLayout::LayoutConfig layout = m_config.dashboard_layout;
    DashboardLayout::Sanitize(layout);

    auto zoneWidgets = [&](DashboardLayout::Zone zone) {
        std::vector<DashboardLayout::WidgetPlacement> result;
        for (const auto& p : layout.widgets) {
            if (p.zone != zone) continue;
            if (editMode ? LayoutPresets::HidesWidget(m_config, p.id, true) : !WidgetSettings::Enabled(m_config, p.id, true)) continue;
            result.push_back(p);
        }
        std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) { return a.order < b.order; });
        return result;
    };
    bool rankHintPlaced = false;
    auto renderZone = [&](DashboardLayout::Zone zone, const char* klass) {
        std::ostringstream z;
        const auto placements = zoneWidgets(zone);
        z << "<div class='" << klass << "' data-zone='" << ZoneName(zone) << "'>";
        if (editMode) {
            z << "<div class='dashboard-drop-slot' data-zone='" << ZoneName(zone)
              << "' data-drop-index='" << (placements.empty() ? 0 : placements.front().order)
              << "'><span class='drop-hint'>── Drop at top ──</span></div>";
        }
        for (size_t index = 0; index < placements.size(); ++index) {
            const auto& placement = placements[index];
            const std::string id = WidgetDomId(placement.id);
            if (editMode && index > 0) {
                z << "<div class='dashboard-drop-slot' data-zone='" << ZoneName(zone)
                  << "' data-drop-index='" << placement.order << "'><span class='drop-hint'>── Drop here ──</span></div>";
            }
            z << "<div class='dashboard-widget card-text-" << m_config.CardTextPercent(placement.id)
              << "' data-widget='" << id << "' data-zone='" << ZoneName(zone) << "' data-order='" << placement.order << "'>"
              << "<div class='dashboard-widget-title' data-action='dashboard-drag' data-widget='" << id << "'><span class='name'>" << Escape(DashboardLayout::GetWidgetDisplayName(placement.id)) << "</span>";
            if (editMode) z << "<span class='badge'>DRAG</span>";
            if (!editMode && !placement.collapsed) z << RenderDashboardControls(placement.id);
            if (editMode || placement.collapsed) {
                z << "<button class='ghost compact dashboard-disclosure' data-action='dashboard-collapse' data-widget='" << id
                  << "' aria-expanded='" << (placement.collapsed ? "false" : "true") << "' aria-label='"
                  << (placement.collapsed ? "Expand " : "Collapse ") << Escape(DashboardLayout::GetWidgetDisplayName(placement.id))
                  << "'><img src='res://images/chevron.png'/></button>";
            }
            z << "</div>";
            if (!placement.collapsed) {
                z << "<div class='live-widget' data-live-widget='" << id
                  << "' data-live-surface='dashboard'>";
                if (zone != DashboardLayout::Zone::Hidden && HasRankHint(placement.id)) {
                    z << "<div class='rank-hint-slot'>";
                    if (!rankHintPlaced) z << RankSourceHintRml(true);
                    z << "</div>";
                    rankHintPlaced = true;
                }
                z << RenderWidget(placement.id, true) << "</div>";
            }
            z << "</div>";
        }
        if (editMode && !placements.empty()) {
            z << "<div class='dashboard-drop-slot end' data-zone='" << ZoneName(zone)
              << "' data-drop-index='" << placements.back().order + 1 << "'><span class='drop-hint'>── Drop at bottom ──</span></div>";
        }
        z << "</div>";
        return z.str();
    };

    std::string updateVersion;
    bool updateFailed = false;
    bool updateDownloading = false;
    bool updateAvailable = false;
    if (m_state) {
        updateDownloading = m_state->ui.updateDownloading;
        updateFailed = m_state->status->updateDownloadFailed.load();
        {
            std::lock_guard lock(m_state->status->updateMutex);
            updateAvailable = m_state->status->updateAvailable.load();
            if (updateAvailable) updateVersion = m_state->status->updateAvailableVersion;
        }
        if (!updateAvailable) {
            m_showUpdatePrompt = false;
        } else if (!m_config.enable_auto_updates && m_promptedUpdateVersion != updateVersion) {
            m_promptedUpdateVersion = updateVersion;
            m_showUpdatePrompt = true;
        }
    }
    const bool dashboardHasVisibleWidgets = !zoneWidgets(DashboardLayout::Zone::Top).empty() ||
                                            !zoneWidgets(DashboardLayout::Zone::Left).empty() ||
                                            !zoneWidgets(DashboardLayout::Zone::Right).empty() ||
                                            !zoneWidgets(DashboardLayout::Zone::Bottom).empty();
    const bool isMaximized = m_hwnd && IsZoomed(m_hwnd);
    std::ostringstream out;
    out << "<div class='dashboard-shell" << (m_config.compact_dashboard ? "" : " dashboard-tiles live-tiles")
        << (editMode ? " dashboard-edit-active" : "")
        << (isMaximized ? " maximized" : "") << "'><div class='dashboard-topbar'><img class='brand-logo' data-action='logo' src='res://images/Logo.png'/>"
        << "<div class='row grow' style='align-items:center'><div class='brand-cluster'><div class='brand-title'>OmniStats <span class='version'>v" << Escape(AppVersion::Current) << "</span></div>";
    if (updateAvailable) {
        std::string updateTooltip;
        if (updateDownloading)
            updateTooltip = updateVersion.empty() ? "Preparing update..." : "Preparing update to v" + updateVersion + "...";
        else if (updateFailed)
            updateTooltip = updateVersion.empty() ? "Update failed - click to retry" : "Update to v" + updateVersion + " failed - click to retry";
        else
            updateTooltip = updateVersion.empty() ? "Update available - click to install and restart" : "Update to v" + updateVersion + " and restart OmniStats";

        out << "<button class='version-update tooltip-host" << (updateDownloading ? " updating" : "")
            << (updateFailed ? " failed" : "") << "' data-action='update-app' aria-label='" << Escape(updateTooltip) << "'>"
            << "<span class='version-update-icon'>&#8635;</span>"
            << "<span class='tooltip-bubble'>" << Escape(updateTooltip) << "</span></button>";
    }
    out << "</div><div id='dashboard-match-status' class='match-status'>{{dashboard_status}}</div></div>"
        << "<div id='tournament-topbar-root'>"
        << (m_config.show_tournaments && m_accountClient && m_accountClient->IsSignedIn() && m_tournamentService ? TournamentUi::RenderTopbar(*m_tournamentService->Snapshot(), static_cast<int64_t>(std::time(nullptr)), m_config.tournament_reminder_standard_only, m_config.tournament_reminder_minutes, m_telemetry.get()) : "")
        << "</div>"
        << "<div id='season-topbar-root'></div>"
        << "<div class='topbar-actions'>"
        << Button("history-open", "History", "ghost compact")
        << Button("accounts-open", "Accounts", "ghost compact")
        << Button("insights-open", "Insights", "ghost compact")
        << (m_proEntryVisible ? Button("pro-open", "Pro", "ghost compact") : "")
        << Button("dashboard-edit", editMode ? "Done editing" : "Edit layout", editMode ? "primary compact" : "ghost compact")
        << Button("open-settings", "Settings", "ghost compact")
        << "<button class='window-control' data-action='window-minimize'><span class='win-icon-min'></span></button>"
        << "<button class='window-control' data-action='window-maximize'>"
        << (isMaximized ? "<span class='win-icon-restore'><span class='restore-back'></span><span class='restore-front'></span></span>"
                        : "<span class='win-icon-max'></span>")
        << "</button>"
        << "<button class='window-control danger' data-action='window-close'><span class='win-icon-close'>&#215;</span></button>"
        << "</div></div>";

    out << "<div id='dashboard-content' class='dashboard-content'>";
    out << RenderReleaseBanners(m_state, m_remoteConfig.get());
    if (!editMode && !dashboardHasVisibleWidgets) {
        out << "<div class='card empty-dashboard'><div class='card-title'>Dashboard panels are hidden</div>"
            << "<div class='setting-help'>Open Settings or Edit layout to show dashboard widgets again.</div></div>";
    }
    out << renderZone(DashboardLayout::Zone::Top, "dashboard-zone-top")
        << "<div class='dashboard-columns'><div class='dashboard-column' style='flex-grow:" << std::max(layout.leftColumnWeight, 0.2f) << "'>" << renderZone(DashboardLayout::Zone::Left, "dashboard-zone-left") << "</div>"
        << "<div class='dashboard-column' style='flex-grow:" << std::max(1.0f - layout.leftColumnWeight, 0.2f) << "'>" << renderZone(DashboardLayout::Zone::Right, "dashboard-zone-right") << "</div></div>"
        << renderZone(DashboardLayout::Zone::Bottom, "dashboard-zone-bottom");
    if (editMode) out << "<div class='dashboard-hidden'><div class='card-title'>Hidden widgets</div>" << renderZone(DashboardLayout::Zone::Hidden, "dashboard-zone-hidden") << Button("reset-dashboard", "Reset dashboard layout", "ghost") << "</div>";
    out << "</div>";
    if (m_showUpdatePrompt && updateAvailable) {
        out << "<div class='dashboard-modal'><div class='card update-dialog'><div class='card-title'>Update available</div><div class='setting-help'>A new version of OmniStats is available";
        if (!updateVersion.empty()) out << ": v" << Escape(updateVersion);
        out << ". OmniStats restarts to finish updating.</div><div class='row gap-sm' style='margin-top:12dp'>" << Button("update-app", "Update and restart", "primary") << Button("dismiss-update", "Later", "ghost") << "</div></div></div>";
    }
    out << "</div>";
    m_dashboardMotion.OnBuild(editMode != m_lastLayoutEdit ? Root("dashboard-content") : nullptr, std::move(layout), editMode,
                              !m_snap.live->inMatch && !(m_state && m_state->ui.showMenu));
    SetRootRml("dashboard-root", out.str());
}

void RmlUiController::ToggleDashboardWidget(DashboardLayout::WidgetId widget) {
    if (!m_snap.live->inMatch) m_dashboardMotion.Capture(*Root("dashboard-content"), widget);
    Config::Update([widget](ConfigData& c) {
        auto& widgets = c.dashboard_layout.widgets;
        auto item = std::ranges::find(widgets, widget, &DashboardLayout::WidgetPlacement::id);
        if (item != widgets.end()) item->collapsed = !item->collapsed;
    });
    m_config = Config::Read();
    RebuildVisibleUi(false, true);
}

void RmlUiController::RepositionDashboardWidget(DashboardLayout::WidgetId widget) {
    using namespace DashboardLayout;
    auto* root = Root("dashboard-root");
    const auto& widgets = m_config.dashboard_layout.widgets;
    const auto item = std::ranges::find(widgets, widget, &WidgetPlacement::id);
    auto* card = root->QuerySelector(".dashboard-widget[data-widget='" + WidgetDomId(widget) + "']");
    auto* destination = root->QuerySelector("[data-zone='" + std::string(ZoneName(item->zone)) + "']");
    auto* source = card->GetParentNode();
    auto* body = card->QuerySelector(".live-widget");

    // Detaching an RmlUi subtree drops all data-for aliases. Rebind only the moved card.
    if (body) SetElementRml(body, "");
    auto detached = source->RemoveChild(card);
    Rml::Element* before = nullptr;
    for (auto it = std::next(item); it != widgets.end() && it->zone == item->zone; ++it) {
        if (!WidgetSettings::Enabled(m_config, it->id, true)) continue;
        before = destination->QuerySelector("[data-widget='" + WidgetDomId(it->id) + "']");
        break;
    }
    card->SetAttribute("data-zone", ZoneName(item->zone));
    destination->InsertBefore(std::move(detached), before);
    if (body) {
        std::string markup = HasRankHint(widget) ? "<div class='rank-hint-slot'></div>" : "";
        markup += RenderWidget(widget, true);
        SetElementRml(body, markup);
    }
    for (auto* zone : {source, destination}) {
        for (int i = 0; i < zone->GetNumChildren(); ++i) {
            auto* child = zone->GetChild(i);
            const auto id = WidgetFromDom(Attribute(child, "data-widget"));
            const auto placement = std::ranges::find(widgets, id, &WidgetPlacement::id);
            if (child->GetAttribute("data-order", -1) != placement->order)
                child->SetAttribute("data-order", placement->order);
        }
        if (source == destination) break;
    }
    if (HasRankHint(widget)) {
        bool first = true;
        for (const char* selector : {".dashboard-zone-top", ".dashboard-zone-left", ".dashboard-zone-right", ".dashboard-zone-bottom"}) {
            Rml::ElementList slots;
            root->QuerySelector(selector)->QuerySelectorAll(slots, ".rank-hint-slot");
            for (auto* slot : slots) {
                if (first != (slot->GetFirstChild() != nullptr)) SetElementRml(slot, first ? RankSourceHintRml(true) : "");
                first = false;
            }
        }
    }
    m_pointerReplayPending = true;
    RequestRender();
}

void RmlUiController::MoveDashboardWidget(DashboardLayout::WidgetId widget, DashboardLayout::Zone zone, int insertIndex) {
    using namespace DashboardLayout;
    const auto& widgets = m_config.dashboard_layout.widgets;
    const auto current = std::ranges::find(widgets, widget, &WidgetPlacement::id);
    if (current == widgets.end()) return;
    const int count = static_cast<int>(std::ranges::count(widgets, zone, &WidgetPlacement::zone));
    int target = insertIndex < 0 ? count : std::min(insertIndex, count);
    if (current->zone == zone) {
        if (current->order < target) --target;
        if (current->order == target) return;
    }
    if (!m_snap.live->inMatch && !(m_state && m_state->ui.showMenu))
        m_dashboardMotion.Capture(*Root("dashboard-content"));
    Config::Update([=](ConfigData& c) {
        for (auto& placement : c.dashboard_layout.widgets) {
            if (placement.id == widget) {
                placement.zone = zone;
                placement.order = target;
                placement.enabled = zone != Zone::Hidden;
            } else if (placement.zone == zone) {
                if (current->zone == zone && placement.order > current->order) --placement.order;
                if (placement.order >= target) ++placement.order;
            }
        }
        Sanitize(c.dashboard_layout);
    });
    m_config = Config::Read();
    RebuildVisibleUi(false, true, widget);
}
