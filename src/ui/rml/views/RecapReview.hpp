#pragma once

#include "database/InsightsReadTypes.hpp"
#include "ui/rml/widgets/RecapGraph.hpp"
#include <RmlUi/Core/DataModelHandle.h>
#include <RmlUi/Core/ObserverPtr.h>
#include <memory>
#include <optional>
#include <span>

class RecapReview {
  public:
    using Rows = std::vector<MatchRow>;
    void Bind(Rml::DataModelConstructor& constructor);
    void SetSession(const SessionRecap& session, bool live);
    const RecapMatchesKey& Key() const {
        return m_key;
    }
    bool HasKey() const {
        return !m_key.account.empty() && (m_key.sessionId > 0 || !m_key.matchGuids.empty());
    }
    bool Refresh(std::shared_ptr<const Rows> rows, bool loading, bool failed, bool roman, float widthDp);
    bool Select(int index);
    bool Hover(int index);
    bool Step(int direction);
    bool SelectPlaylist(int index);
    void StartPlotMotion(Rml::Element& card);
    void ResetPlotMotion();
    bool Loading() const {
        return m_loading;
    }
    bool Previewing() const {
        return m_active != m_selected;
    }
    int Selected() const {
        return m_selected;
    }
    int Count() const {
        return m_rows ? static_cast<int>(m_rows->size()) : 0;
    }

  private:
    struct Point {
        int index = 0;
        Rml::String x, y, left, width;
        bool rated = false, tick = true, win = false, estimated = false;
    };
    struct Playlist {
        Rml::String key, name;
        int index = 0, latest = 0;
    };
    struct Game {
        Rml::String title, matchId, result, description, teammates, player, rank, icon, rating, delta;
        Rml::String cursorX, cursorY, callout;
        int tone = 0;
        bool win = false, legacy = false, alignRight = false;
    };
    struct Stat {
        Rml::String label, game, session;
    };

    void Dirty(const char* name);
    void BuildPlot();
    void ShowGame(int index);
    void ResetSelection();
    std::optional<Rml::DataModelHandle> m_handle;
    RecapMatchesKey m_key;
    std::shared_ptr<const Rows> m_rows;
    std::vector<Playlist> m_playlists;
    std::vector<int> m_playlistByGame;
    std::vector<Point> m_points;
    std::vector<RecapGraph::Boundary> m_rules;
    Rml::ObserverPtr<Rml::Element> m_motionCard;
    std::vector<Rml::String> m_curves;
    std::vector<Stat> m_stats;
    Game m_game;
    Rml::String m_first, m_last, m_startY, m_min, m_max, m_threshold, m_note, m_playlistLabel;
    int64_t m_start = 0;
    int m_totalGames = 0, m_selected = -1, m_active = -1, m_playlist = -1;
    bool m_live = false, m_roman = true, m_loading = false, m_failed = false;
    bool m_hasRatings = false, m_hasMatches = false, m_prev = false, m_next = false, m_pinned = false;
    float m_width = 0;
};
