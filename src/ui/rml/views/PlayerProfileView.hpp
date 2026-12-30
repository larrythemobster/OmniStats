#pragma once

#include <RmlUi/Core/DataModelHandle.h>
#include <RmlUi/Core/Types.h>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "core/accounts/AccountManager.hpp"
#include "core/accounts/PlayerScout.hpp"
#include "ui/rml/widgets/RankHistoryChart.hpp"

namespace Rml {
    class Context;
}

struct ProfilePlaylistCard {
    // change and points cover the chosen period.
    Rml::String key, label, icon, mmr, change, change_class, points;
    bool active = false;
};

struct ProfileChangeRow {
    Rml::String when, rank, rank_color, mmr, change, change_class;
};

struct ProfileDay {
    Rml::String key, date, summary, icon, rank, rank_color, moved_from, mmr, change, change_class, action;
    bool can_open = false;
    std::vector<ProfileChangeRow> rows; // filled only while the day is open
};

struct ProfileRating {
    int mmr = 0;
    std::string tier;
    bool operator==(const ProfileRating&) const = default;
};
using ProfileRatings = std::map<std::string, ProfileRating>;

struct PlayerProfileRequest {
    std::string primaryId;
    std::string name;
    std::string trackerUrl;
    std::string playlist; // shown first when it has a rating
    std::string lineColor;
    bool self = false;
    bool canNote = false;
    bool romanNumerals = false;
};

// One player's rank history, opened by clicking their name.
class PlayerProfileView {
  public:
    bool Create(Rml::Context* context);
    void Reset();

    void Open(PlayerProfileRequest request);
    void Close();
    const std::string& PrimaryId() const {
        return m_request.primaryId;
    }
    bool IsSelf() const {
        return m_request.self;
    }

    // Ratings from the live lobby, which can be newer than the saved history.
    void SetRatings(ProfileRatings ratings, int64_t nowUnix = 0);
    void SetHistory(AccountManagerService::PlayerHistory history, int64_t nowUnix = 0);
    void SetScout(const std::optional<PlayerScoutProfile>& profile);
    void SelectPlaylist(const std::string& playlist);
    void SelectWindow(const std::string& window);
    void ToggleDay(const std::string& day);

    // 1v1, 2v2 and 3v3.
    const std::vector<ProfilePlaylistCard>& Cards() const {
        return m_cards;
    }
    const std::vector<ProfilePlaylistCard>& ExtraCards() const {
        return m_extraCards;
    }
    const RankChartView& Chart() const {
        return m_chart;
    }
    // Newest first.
    const std::vector<ProfileDay>& Days() const {
        return m_days;
    }
    bool ShowsTogether() const {
        return m_together;
    }
    const std::string& Note() const {
        return m_note;
    }
    const std::string& SelectedPlaylist() const {
        return m_playlist;
    }

  private:
    void Dirty(const char* name);
    void Rebuild();
    void RebuildDays(const std::vector<TrackedAccounts::RankObservation>& series, int64_t now);

    Rml::DataModelHandle m_handle;
    bool m_bound = false;

    PlayerProfileRequest m_request;
    AccountManagerService::PlayerHistory m_history;
    ProfileRatings m_ratings;
    int64_t m_nowUnix = 0;
    int64_t m_ratingsAtUnix = 0;
    bool m_playlistChosen = false;

    bool m_open = false;
    bool m_canNote = false;
    Rml::String m_playerName, m_platformLabel, m_platformClass, m_accountLabel, m_trackerUrl;
    std::vector<ProfilePlaylistCard> m_cards, m_extraCards;
    std::string m_playlist;
    std::string m_window = "month";
    Rml::String m_playlistLabel, m_rankIcon, m_rank, m_rankColor, m_mmr, m_change, m_changeClass, m_peak;
    RankChartView m_chart;
    Rml::String m_note;
    std::vector<ProfileDay> m_days;
    std::string m_openDay;
    bool m_together = false;
    Rml::String m_scoutWith, m_scoutAgainst, m_scoutLast;
};
