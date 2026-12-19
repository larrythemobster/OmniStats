#pragma once

#include "pro/ProEngine.hpp"

class DatabaseManager;
struct SessionRecap;

struct ProChallengeState {
    ProProgress::Challenge challenge;
    std::vector<ProProgress::ChallengeMatch> matches;
    ProEngine::ChallengeProgress progress;
    // Games this sync added.
    int recorded = 0;
};

// Run on a background task.
class ProInputs {
  public:
    static ProEngine::CoachInput Coach(ProEngine::TrendsInput&& history, const SessionRecap& recap, int playlistId);
    static void LoadCoachingHistory(DatabaseManager& db, ProEngine::CoachInput& input);
    static void SaveCoaching(DatabaseManager& db, const ProEngine::CoachInput& input, const ProEngine::CoachReport& report);
    static ProEngine::TrendsInput Trends(DatabaseManager& db, const std::string& primaryId);
    static ProEngine::DuoInput Duo(DatabaseManager& db, const std::string& primaryId);
    static ProEngine::WrappedInput Wrapped(DatabaseManager& db, const std::string& primaryId, int season);
    // Records matches played since the active challenge started and finishes it once all its games are in.
    // Returns the active challenge, or the one this call finished.
    static std::optional<ProChallengeState> SyncChallenge(DatabaseManager& db, const std::string& primaryId);
    static ProEngine::ChallengePlan StartChallenge(DatabaseManager& db, const EntitlementSnapshot& entitlement, const std::string& primaryId,
                                                   const std::string& findingId, int playlistId, int games);
    static bool CancelChallenge(DatabaseManager& db, const std::string& primaryId);
    // Finished and cancelled challenges, newest first.
    static std::vector<ProChallengeState> PastChallenges(DatabaseManager& db, const std::string& primaryId, int limit);
};
