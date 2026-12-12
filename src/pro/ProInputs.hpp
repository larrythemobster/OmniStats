#pragma once

#include "pro/ProEngine.hpp"

class DatabaseManager;

// Run on a background task. Each call holds one database read lease.
class ProInputs {
  public:
    static ProEngine::CoachInput Coach(DatabaseManager& db, const std::string& primaryId, int64_t sessionId, int playlistId);
    static ProEngine::TrendsInput Trends(DatabaseManager& db, const std::string& primaryId);
    static ProEngine::DuoInput Duo(DatabaseManager& db, const std::string& primaryId);
    static ProEngine::WrappedInput Wrapped(DatabaseManager& db, const std::string& primaryId, int season);
};
