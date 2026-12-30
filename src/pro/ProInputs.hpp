#pragma once

#include "pro/ProEngine.hpp"

class DatabaseManager;
struct MatchDetail;
struct SessionRecap;

struct ProChallengeState {
    ProProgress::Challenge challenge;
    std::vector<ProProgress::ChallengeMatch> matches;
    ProEngine::ChallengeProgress progress;
    // Games this sync added.
    int recorded = 0;
};

struct FreeCoachReport {
    // Has findings only while a free report is available.
    ProEngine::CoachReport report;
    int64_t sessionAtUnix = 0, nextAtUnix = 0;
    // The latest finished session this week, when it couldn't produce a report.
    bool hasSession = false;
    int sessionMatches = 0, baselineMatches = 0;
    int64_t sessionId = 0;
    int playlistId = -1;
};

// Ranked 1v1, 2v2 and 3v3 games from the last 30 days.
struct ReplayCoverage {
    int games = 0, analyzed = 0;
    bool operator==(const ReplayCoverage&) const = default;
};

class ProReportScope {
  public:
    // True when both the shared match list and all displayed reports must be replaced.
    bool Changed(const std::string& account, uint64_t historyRevision, int64_t checkedAtUnix, int64_t nowUnix);

  private:
    std::string m_account;
    uint64_t m_revision = 0;
    int64_t m_checkedAt = 0, m_hour = 0;
};

// One set of requested or displayed reports for a single history snapshot.
struct ProReports {
    struct Session {
        int64_t id = 0, start = 0, end = 0;
        int games = 0, playlist = -1;
        bool live = false;
        bool operator==(const Session&) const = default;
    };
    struct Party {
        std::string sort, season;
        int days = 0;
        bool operator==(const Party&) const = default;
    };
    std::optional<Session> coach;
    std::optional<Party> duo;
    std::optional<int> roadmap, wrapped;
    bool challenges = false, trends = false;

    ProReports Missing(const ProReports& displayed) const;
    bool operator==(const ProReports&) const = default;
};

namespace ProEngine::Samples {
    ProChallengeState Challenge();
}

// Run on a background task.
class ProInputs {
  public:
    static ProEngine::ReviewInput Review(const MatchDetail& detail, const std::string& account);
    // The saved replay file, or an empty path when it isn't on this PC.
    static std::wstring LocalReplay(DatabaseManager& db, const std::string& matchGuid);
    static ProEngine::CoachInput Coach(const ProEngine::TrendsInput& history, const SessionRecap& recap, int playlistId);
    // Issues at most one report per account a week, for the newest finished session with something to report.
    static FreeCoachReport FreeCoach(DatabaseManager& db, const EntitlementSnapshot& entitlement, const std::string& primaryId, int64_t nowUnix);
    static ReplayCoverage Replays(DatabaseManager& db, const std::string& primaryId);
    static void LoadCoachingHistory(DatabaseManager& db, ProEngine::CoachInput& input);
    static void LoadWeeklyHistory(DatabaseManager& db, ProEngine::TrendsInput& input);
    static std::optional<ProProgress::CoachingReport> CoachingRecord(const ProEngine::CoachInput& input, const ProEngine::CoachReport& report);
    static bool SaveShownCoaching(DatabaseManager& db, ProProgress::CoachingReport saved, int64_t shownAtUnix);
    static ProEngine::TrendsInput Trends(DatabaseManager& db, const std::string& primaryId);
    static ProEngine::FieldMapsInput FieldMaps(DatabaseManager& db, const std::string& primaryId, int playlistId, int days);
    static ProEngine::DuoInput Duo(DatabaseManager& db, const std::string& primaryId);
    static ProEngine::WrappedInput Wrapped(DatabaseManager& db, const ProEngine::DuoInput& history, int season);
    // Records matches played since the active challenge started and finishes it once all its games are in.
    // Returns the active challenge, or the one this call finished.
    static std::optional<ProChallengeState> SyncChallenge(DatabaseManager& db, const std::string& primaryId);
    static ProEngine::ChallengePlan StartChallenge(DatabaseManager& db, const EntitlementSnapshot& entitlement, const std::string& primaryId,
                                                   const std::string& findingId, int playlistId, int games);
    static bool CancelChallenge(DatabaseManager& db, const std::string& primaryId);
    // Adds the saved rank goal and Coach reports for the playlist; `matches` may span every playlist.
    static ProEngine::RoadmapInput Roadmap(DatabaseManager& db, const std::string& primaryId, int playlistId,
                                           const std::vector<ProEngine::Match>& matches);
    // The ranked 1v1, 2v2 or 3v3 playlist played most in the last 90 days; Doubles when none.
    static int DefaultRoadmapPlaylist(const std::vector<ProEngine::Match>& matches);
    // Tier 0 clears the goal so the roadmap suggests one.
    static bool SetRankGoal(DatabaseManager& db, const std::string& primaryId, int playlistId, int targetTier);
    // Finished and cancelled challenges, newest first.
    static std::vector<ProChallengeState> PastChallenges(DatabaseManager& db, const std::string& primaryId, int limit);
};
