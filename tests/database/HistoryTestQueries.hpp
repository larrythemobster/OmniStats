#pragma once

#include "database/DatabaseManager.hpp"
#include "database/repository/HistoryRepository.hpp"

inline auto ReadStoredRecentMatches(DatabaseManager& db, std::string_view account, int limit = kPreviousGamesDefaultLimit) {
    database::sqlite::Connection connection(db.GetRawDb(), false);
    return database::repository::HistoryRepository::GetRecentMatchHistory(connection, account, limit);
}

inline auto ReadStoredLifetimeMmr(DatabaseManager& db, std::string_view account, std::string_view playlist) {
    database::sqlite::Connection connection(db.GetRawDb(), false);
    return database::repository::HistoryRepository::GetLifetimeMmrHistory(connection, account, playlist);
}
