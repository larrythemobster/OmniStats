#pragma once

#include "pro/ProEngine.hpp"

class DatabaseManager;
struct SessionRecap;

// Run on a background task.
class ProInputs {
  public:
    static ProEngine::CoachInput Coach(ProEngine::TrendsInput&& history, const SessionRecap& recap, int playlistId);
    static void LoadCoachingHistory(DatabaseManager& db, ProEngine::CoachInput& input);
    static void SaveCoaching(DatabaseManager& db, const ProEngine::CoachInput& input, const ProEngine::CoachReport& report);
    static ProEngine::TrendsInput Trends(DatabaseManager& db, const std::string& primaryId);
    static ProEngine::DuoInput Duo(DatabaseManager& db, const std::string& primaryId);
    static ProEngine::WrappedInput Wrapped(DatabaseManager& db, const std::string& primaryId, int season);
};
