#pragma once

#include "core/game/SeasonCalendar.hpp"
#include <cstdint>
#include <optional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

enum class LocalDataExport { Matches,
                             Full,
                             Backup };

struct DbMergeResult {
    int matchesImported = 0;
    int matchesSkipped = 0;
    int playersImported = 0;
    bool success = false;
    std::string error;
    bool matchesCommitted = false;
};

struct DejaVuImportResult {
    bool imported = false;
    int players = 0;
    std::string error;
};

enum class TrackedAccountInsertResult {
    Inserted,
    AlreadyExists,
    Failed
};

struct TrackedAccountReward {
    int season = 0;
    int level = 0;
    int wins = 0;
    int64_t observedAt = 0;
};
struct SeasonPlaylistSummary {
    int wins = 0;
    int losses = 0;
    std::optional<int> mmrChange;
    bool ratingIncludesLegacy = false;
    int peakMmr = 0;
    std::string peakRank;
};

struct SeasonSummary {
    SeasonRecord season;
    int wins = 0;
    int losses = 0;
    double winRate = 0;
    std::map<std::string, SeasonPlaylistSummary> playlists;
    std::optional<int> totalMmrChange;
    int peakMmr = 0;
    std::string peakRank;
    std::string peakPlaylist;
    bool ratingIncludesLegacy = false;
    int64_t endExclusive = 0;
    bool hasMatches = false;
};

struct SeasonSummariesKey {
    explicit SeasonSummariesKey(std::string_view id) : account(id) {}

    bool operator==(const SeasonSummariesKey&) const = default;
    bool operator==(std::string_view id) const {
        return account == id;
    }

    std::string account;
};

struct ReplayUploadRecord {
    int64_t id = 0;
    std::string filePath;
    std::string fileName;
    std::string matchGuid;
    std::string state; // pending, uploading, done, duplicate, failed, skipped, review
    int attempts = 0;
    int64_t nextAttemptAt = 0;
    int lastHttpStatus = 0;
    std::string lastError;
    std::string ballchasingId;
    std::string ballchasingUrl;
    int64_t createdAt = 0;
    int64_t updatedAt = 0;
    std::string destinationFingerprint;
    std::string visibility;
    bool keepPrivate = false;
    int lifetimeAttempts = 0;
};

struct ReplayMatchInfo {
    std::string matchGuid;
    std::optional<bool> ranked;
    std::optional<bool> win;
};

struct ReplayAnalysisTarget {
    int64_t id = 0;
    std::string filePath;
    int version = 0;
};

struct PlayerStatRow {
    int64_t matchId = 0;
    std::string matchGuid;
    int64_t timestampUnix = 0;
    std::string playlist;
    int playlistId = -1;
    bool win = false;
    int ourScore = 0;
    int theirScore = 0;
    std::optional<int> score;
    int goals = 0;
    int assists = 0;
    int saves = 0;
    int shots = 0;
    int demos = 0;
    std::optional<int> touches;
    std::optional<int> carTouches;
    std::optional<float> maxGoalSpeed;
    std::optional<float> fastestGoalTime;
    bool hasLocalStats = false;
    int boostCollected = 0;
    int demoed = 0;
    int crossbars = 0;
    std::optional<float> hardestCrossbar;
    std::optional<float> maxBallSpeed;
    int ownGoals = 0;
    std::optional<float> durationSeconds;
    std::optional<float> overtimeSeconds;
    int statsVersion = 1;
};
