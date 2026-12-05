#pragma once

// Telemetry values that change while a match is running. The RmlUi data model
// named "live" binds these fields, and widget markup references them with
// {{field}} text and data-class-* expressions, so a telemetry tick updates only
// the text nodes whose bound value changed.

#include <RmlUi/Core/DataModelHandle.h>
#include <RmlUi/Core/Types.h>

#include <array>
#include <memory>
#include <string>

#include "core/config/Config.hpp"
#include "core/game/StatsScope.hpp"

struct LiveMatchSnapshot;
struct RmlRenderSnapshot;

namespace Rml {
    class Context;
}

struct LiveValues {
    Rml::String match_saves;
    Rml::String match_shots;
    Rml::String match_assists;
    Rml::String match_demos;
    Rml::String match_demoed;
    Rml::String match_crossbars;
    Rml::String match_max_goal_speed;
    Rml::String last_goal_speed;
    Rml::String match_max_ball_speed;
    Rml::String match_hardest_crossbar;
    Rml::String match_fastest_goal;
    Rml::String match_own_goals;
    Rml::String match_kickoff_first_hit;

    Rml::String session_record;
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

LiveValues ComputeLiveValues(const LiveMatchSnapshot& snapshot, const ConfigData& config);

class RmlLiveModel {
  public:
    // Must run before any document that references the model is loaded.
    bool Create(Rml::Context* context);
    void Reset();

    const LiveValues& Values() const {
        return m_values;
    }

    // Returns true when any bound value changed.
    bool Refresh(std::shared_ptr<const LiveMatchSnapshot> snapshot, const ConfigData& config);

    bool RefreshGamemodeBreakdown(const RmlRenderSnapshot& snapshot, const ConfigData& config);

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

    bool SetValues(LiveValues values);
    void Dirty(const char* name);

    Rml::DataModelHandle m_handle;
    bool m_bound = false;
    LiveValues m_values;
    GamemodeBreakdownViewModel m_gamemodes;
    std::shared_ptr<const LiveMatchSnapshot> m_lastInput;
    bool m_lastImperial = false;
    bool m_lastCrossbarSpeed = false;
};
