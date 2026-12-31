#pragma once

// Telemetry values that change while a match is running. The RmlUi data model
// named "live" binds these fields, and widget markup references them with
// {{field}} text and data-class-* expressions, so a telemetry tick updates only
// the text nodes whose bound value changed.

#include <RmlUi/Core/DataModelHandle.h>
#include <RmlUi/Core/Types.h>

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "core/config/Config.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "core/game/StatsScope.hpp"
#include "ui/rml/controller/NumberMotion.hpp"

struct LiveMatchSnapshot;
struct PlayerData;
struct RmlRenderSnapshot;
struct SessionGraph;
struct LifetimeMmrSeries;

namespace Rml {
    class Context;
}

struct LiveMatchStat {
    Rml::String you, lobby;
    bool Measured();
    bool operator==(const LiveMatchStat&) const = default;
};

struct LiveMatchStats {
    LiveMatchStat goals, shots, saves, assists, demos, demoed;
    LiveMatchStat max_goal_speed, last_goal_speed, max_ball_speed;
    LiveMatchStat crossbars, hardest_crossbar, fastest_goal, kickoff_touch, own_goals;
    bool has_match = false;
    bool show_own_goals = false;
    bool HasStats();
    bool operator==(const LiveMatchStats&) const = default;
};

struct LiveValues {
    LiveMatchStats match_stats;

    Rml::String session_record;
    Rml::String session_wins;
    Rml::String session_losses;
    Rml::String session_goals;
    Rml::String session_saves;
    Rml::String session_assists;
    Rml::String session_demos;
    Rml::String session_boost;
    Rml::String session_goal_participation;
    Rml::String session_mmr;
    Rml::String session_net;

    Rml::String demo_game_count;
    Rml::String demo_game_kd;
    Rml::String demo_session_count;
    Rml::String demo_session_kd;

    Rml::String roster_arena;
    Rml::String dashboard_status;

    // -1 loss, 0 neutral, +1 win. Markup maps these to the win/loss/muted classes.
    int session_mmr_tone = 0;
    int demo_game_tone = 0;
    int demo_session_tone = 0;
};

LiveValues ComputeLiveValues(const LiveMatchSnapshot& snapshot, const ConfigData& config,
                             StatsApiConfig::Connection connection = StatsApiConfig::Connection::Disconnected);

struct OverlayCardView {
    struct Widget {
        bool visible = false;
        bool first = false;
        bool roster_footer = false;
    };

    std::vector<Widget> widgets;
    bool visible = false;
    // fading out with its last contents until leaveAtMs
    bool leaving = false;
    int64_t leaveAtMs = 0;
    bool multiple = false;
    Rml::String left = "0dp";
    Rml::String top = "0dp";
    Rml::String width = "220dp";
};

struct MmrGraphView {
    struct Pan {
        Rml::String range;
        bool can_pan_older = false;
        bool can_pan_newer = false;
        bool operator==(const Pan&) const = default;
    };

    struct PanRows {
        using value_type = Pan;
        Pan value;
        Pan* begin() {
            return &value;
        }
        size_t size() const {
            return value.range.empty() ? 0 : 1;
        }
        bool operator==(const PanRows&) const = default;
    };

    struct Band {
        Rml::String css_class = "graph-band";
        Rml::String top, height, tint, color, name, floor;
        bool operator==(const Band&) const = default;
    };

    struct Boundary {
        Rml::String css_class, top, color, tooltip;
        bool below = false;
        bool operator==(const Boundary&) const = default;
    };

    struct Segment {
        Rml::String points;
        bool operator==(const Segment&) const = default;
    };

    struct Tick {
        Rml::String x;
        int number = 0;
        bool operator==(const Tick&) const = default;
    };
    struct Point {
        Rml::String css_class, x, y, hit_width, hit_margin, tooltip_left, tooltip;
        bool below = false;
        bool operator==(const Point&) const = default;
    };

    Rml::String category, category_label, mode, session_title, viewing_account, height;
    Rml::String empty_text, empty_hint, alternate_category, latest_delta;
    Rml::String baseline, upgrade_x;
    Rml::String first_label, last_label, neutral_label;
    Rml::String halo_class, halo_x, halo_y;
    int arrival = 0;
    Rml::String grid_mid, grid_mid_label;
    int grid_upper = 0, grid_center = 0, grid_lower = 0;
    bool has_points = false;
    PanRows pan;
    std::vector<Band> bands;
    std::vector<Boundary> boundaries;
    std::vector<Segment> segments;
    std::vector<Point> points;
    std::vector<Tick> ticks;
    bool operator==(const MmrGraphView&) const = default;
};

class RmlLiveModel {
  public:
    // Must run before any document that references the model is loaded.
    bool Create(Rml::Context* context);
    void Reset();

    const LiveValues& Values() const {
        return m_values;
    }

    // Returns true when any bound value changed.
    bool Refresh(std::shared_ptr<const LiveMatchSnapshot> snapshot, const ConfigData& config, StatsApiConfig::Connection connection);

    bool RefreshGamemodeBreakdown(const RmlRenderSnapshot& snapshot, const ConfigData& config);
    bool RefreshRankWidgets(const RmlRenderSnapshot& snapshot, const ConfigData& config,
                            MmrCategory rosterCategory, MmrCategory progressCategory, bool sessionExpired, bool animateProgress);

    enum class Promotion { None,
                           Division,
                           Tier };
    // percent of the track; the bar is laid out at the larger end
    struct RankLeg {
        float from = 0.f;
        float to = 0.f;
        float seconds = 0.f;
        // time at the full bar before the new rank replaces it
        float hold = 0.f;
        Promotion promoted = Promotion::None;
    };
    std::optional<RankLeg> TakeRankLeg() {
        return std::exchange(m_rankLeg, {});
    }
    void FinishRankLeg();
    // Session values that changed since the last call.
    std::vector<NumberMotion::Change> TakeNumberChanges() {
        return std::exchange(m_numberChanges, {});
    }
    // Rows added above the previous newest game since the last call.
    int TakeNewGames() {
        return std::exchange(m_newGames, 0);
    }
    bool RefreshPreviousGames(const RmlRenderSnapshot& snapshot, int configuredLimit, uint64_t historyVersion);
    bool RefreshStreaksStats(const RmlRenderSnapshot& snapshot, bool showLongestLoss);
    bool RefreshMmrGraph(const RmlRenderSnapshot& snapshot, const ConfigData& config, MmrCategory category, int offset, float heightScale);
    const MmrGraphView& MmrGraph() const {
        return m_mmrGraph;
    }
    std::vector<OverlayCardView>& OverlayCards() {
        return m_overlayCards;
    }
    void DirtyOverlayCards();
    bool SetOverlayExpanded(bool expanded);

  private:
    struct GamemodeBreakdownViewModel {
        struct Row {
            Rml::String mode;
            int wins = 0;
            int losses = 0;
            int total = 0;
            Rml::String Percent();
            bool operator==(const Row&) const = default;
        };

        struct Rows {
            using value_type = Row;
            std::array<Row, 3> values;
            size_t count = 0;
            auto begin() {
                return values.begin();
            }
            size_t size() const {
                return count;
            }
            bool operator==(const Rows&) const = default;
        };

        Rows rows;
        GamemodeBreakdownScope scope = GamemodeBreakdownScope::CurrentSession;
        Rml::String ScopeOption();
        bool operator==(const GamemodeBreakdownViewModel&) const = default;
    };

    struct DisplayLabel {
        std::string text;
        bool operator==(const DisplayLabel&) const = default;
    };

    struct Scout {
        std::string css_class, label, preview;
        bool has_preview = false;
        bool operator==(const Scout&) const = default;
    };

    struct ScoutAction {
        using value_type = Scout;
        Scout value;
        Scout* begin() {
            return &value;
        }
        size_t size() const {
            return value.label.empty() ? 0 : 1;
        }
        bool operator==(const ScoutAction&) const = default;
    };

    struct RosterPlayer {
        std::string name, primary_id, profile_id, profile_action;
        std::string platform, platform_class;
        std::string rank_label, rank_color, rank_tip, rank_icon, rank_source;
        std::array<std::string, 4> divisions;
        std::string match_count, wins;
        std::string streak_label;
        int streak = 0;
        ScoutAction scout;
        std::vector<DisplayLabel> tags;
        std::string with_record, with_tip, against_record, against_tip;
        bool self = false;
        bool first_encounter = false;
        bool operator==(const RosterPlayer&) const = default;
    };

    struct RosterTeam {
        std::string label, css_class;
        std::vector<RosterPlayer> players;
        bool operator==(const RosterTeam&) const = default;
    };

    struct RosterViewModel {
        std::string category, category_label, playlist_icon, streak_playlist;
        std::array<RosterTeam, 2> teams;
        bool HasPlayers() {
            return !teams[0].players.empty() || !teams[1].players.empty();
        }
        bool operator==(const RosterViewModel&) const = default;
    };

    struct RankSourceHint {
        std::string message, action, button;
        bool operator==(const RankSourceHint&) const = default;
    };

    struct LobbyCell {
        std::string rank, rating, matches, tooltip, color, placeholder;
        bool operator==(const LobbyCell&) const = default;
    };

    struct LobbyRow {
        std::string name, platform, platform_class;
        std::vector<LobbyCell> cells;
        bool self = false;
        bool operator==(const LobbyRow&) const = default;
    };

    struct LobbyRanksViewModel {
        std::vector<DisplayLabel> columns;
        std::vector<LobbyRow> rows;
        bool operator==(const LobbyRanksViewModel&) const = default;
    };

    struct RankDelta {
        std::string value, tooltip, css_class;
        bool operator==(const RankDelta&) const = default;
    };

    struct RankProgressViewModel {
        std::string empty_text, rank, rank_color, next_rank, next_color;
        std::string note, position, track_color;
        RankDelta lower, upper;
        bool available = false;
        bool placement = false;
        // not bound, only used to compare views
        std::string key, tier;
        float percent = -1.f;
        int floor = 0;
        bool top = false;
        bool operator==(const RankProgressViewModel&) const = default;
    };

    struct RankWidgetsInput {
        uint64_t roster_version, notes_version;
        int streak_playlist_id;
        MmrCategory roster_category, progress_category;
        decltype(ConfigData::lobby_rank_columns) columns;
        bool extra_playlists, rank_icons, roman_numerals, account_wins;
        bool ranks_on, network_available, session_expired;
        bool dashboard;
        bool operator==(const RankWidgetsInput&) const = default;
    };

    struct LegacyRatingCell {
        using value_type = bool;
        bool present = false;
        bool* begin() {
            return &present;
        }
        size_t size() const {
            return present ? 1 : 0;
        }
        bool operator==(const LegacyRatingCell&) const = default;
    };

    struct PreviousGameCard {
        Rml::String css_class, action, match_id, guid;
        Rml::String playlist, score, rating, time, last_score;
        LegacyRatingCell legacy;
        bool operator==(const PreviousGameCard&) const = default;
    };

    struct PreviousGamesViewModel {
        Rml::String heading = "Previous Games";
        Rml::String empty_text;
        std::vector<PreviousGameCard> cards;
        bool operator==(const PreviousGamesViewModel&) const = default;
    };

    struct PreviousGamesInput {
        uint64_t recent_revision, history_version;
        int limit;
        bool operator==(const PreviousGamesInput&) const = default;
    };

    struct StreaksStatsViewModel {
        Rml::String current;
        int current_tone = 0;
        int longest_win = 0;
        int longest_loss = 0;
        bool show_longest_loss = false;
        bool operator==(const StreaksStatsViewModel&) const = default;
    };

    struct StreaksStatsInput {
        uint64_t account_stats_revision;
        bool show_longest_loss;
        bool operator==(const StreaksStatsInput&) const = default;
    };

    bool BindOverlayCards(Rml::DataModelConstructor& constructor);
    bool BindRankWidgets(Rml::DataModelConstructor& constructor);
    bool BindHistoryWidgets(Rml::DataModelConstructor& constructor);
    struct MmrGraphInput {
        std::shared_ptr<const SessionGraph> projection;
        std::shared_ptr<const LifetimeMmrSeries> history;
        MmrCategory category;
        int offset, lifetime_key;
        float height;
        bool lifetime, roman_numerals, show_extras;
        bool operator==(const MmrGraphInput&) const = default;
    };

    bool BindMmrGraph(Rml::DataModelConstructor& constructor);
    static MmrGraphView BuildMmrGraph(const RmlRenderSnapshot& snapshot, const MmrGraphInput& input);

    static RosterViewModel BuildRoster(const RmlRenderSnapshot& snapshot, const ConfigData& config,
                                       MmrCategory category, bool ranksOn, int streakPlaylistId);
    static LobbyRanksViewModel BuildLobbyRanks(const RmlRenderSnapshot& snapshot, const ConfigData& config, bool ranksOn);
    RankProgressViewModel BuildRankProgress(const RmlRenderSnapshot& snapshot, const ConfigData& config, MmrCategory category);
    static std::string RankPosition(float percent);
    void SetRankProgress(RankProgressViewModel next, bool animate);
    static Promotion PromotionBetween(const RankProgressViewModel& before, const RankProgressViewModel& after);
    void StartRankLeg(RankProgressViewModel view, float from, float to, std::optional<RankProgressViewModel> after = {}, Promotion promoted = Promotion::None);
    void ShowRankProgress(RankProgressViewModel view, RankLeg leg = {});

    bool SetValues(LiveValues values);
    void Dirty(const char* name);

    Rml::DataModelHandle m_handle;
    bool m_bound = false;
    LiveValues m_values;
    std::vector<OverlayCardView> m_overlayCards;
    MmrGraphView m_mmrGraph;
    std::optional<MmrGraphInput> m_lastMmrGraphInput;
    std::string m_mmrGraphAccount, m_mmrGraphAccountLabel;
    bool m_overlayExpanded = false;
    GamemodeBreakdownViewModel m_gamemodes;
    RosterViewModel m_roster;
    RankSourceHint m_rankSourceHint;
    LobbyRanksViewModel m_lobbyRanks;
    RankProgressViewModel m_rankProgress;
    std::shared_ptr<const PlayerData> m_rankProfile;
    RankProgressViewModel m_rankSeen;
    std::optional<RankProgressViewModel> m_rankNext;
    std::optional<RankLeg> m_rankLeg;
    std::optional<RankWidgetsInput> m_lastRankWidgetsInput;
    std::string m_lastRankWidgetsPrimaryId;
    PreviousGamesViewModel m_previousGames;
    int m_newGames = 0;
    std::vector<NumberMotion::Change> m_numberChanges;
    StreaksStatsViewModel m_streaksStats;
    Rml::String m_legacyRatingTooltip;
    std::optional<PreviousGamesInput> m_lastPreviousGamesInput;
    std::optional<StreaksStatsInput> m_lastStreaksStatsInput;
    std::shared_ptr<const LiveMatchSnapshot> m_lastInput;
    StatsApiConfig::Connection m_lastConnection = StatsApiConfig::Connection::Disconnected;
    bool m_lastImperial = false;
    bool m_lastCrossbarSpeed = false;
};
