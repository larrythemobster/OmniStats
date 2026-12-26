#pragma once

#include "pro/ProEngine.hpp"

#include <RmlUi/Core/DataModelHandle.h>
#include <RmlUi/Core/Types.h>

struct ProPartyRow;

class ProOverviewView {
  public:
    void Bind(Rml::DataModelConstructor& constructor);
    void Attach(std::optional<Rml::DataModelHandle> handle) {
        m_handle = handle;
    }
    void SetPage(const std::string& page);
    const Rml::String& Page() const {
        return m_page;
    }
    // Field maps and Replay habits share one report job, playlist and date range.
    bool ShowsFieldReports() const {
        return m_page == "maps" || m_page == "replays";
    }
    bool SetAccount(const EntitlementSnapshot& entitlement, int64_t now);
    void SetWeek(const ProEngine::WeekSummary& week);
    void SetRoadmap(const ProEngine::RoadmapReport& roadmap, int playlistId);
    void SetCoach(const ProEngine::CoachReport& report);
    void SetTeammate(const std::vector<ProEngine::PartyResult>& duos, const std::vector<ProPartyRow>& rows);

  private:
    void Dirty(const char* name);
    std::optional<Rml::DataModelHandle> m_handle;
    Rml::String m_page, m_trial;
    bool m_signedOut = false;
    Rml::String m_playlist, m_rank, m_mmrChange, m_mmrSample, m_winRate;
    int m_matches = 0, m_tone = 0;
    Rml::String m_roadmapPlaylist, m_focus, m_improvement, m_weakness, m_teammate;
};
