#include "pro/ProInputs.hpp"

#include "database/DatabaseManager.hpp"
#include "database/repository/HistoryRepository.hpp"
#include "database/repository/SeasonRepository.hpp"
#include "database/sqlite/Statement.hpp"

#include <algorithm>
#include <utility>

namespace {
    using database::repository::AnalyticsWindow;
    using database::repository::HistoryRepository;
    using database::repository::SeasonRepository;
    using database::sqlite::Connection;
    using database::sqlite::Statement;

    std::vector<ProEngine::Match> History(Connection& db, const std::string& account, const AnalyticsWindow& window) {
        auto rows = HistoryRepository::GetAnalysisHistory(db, account, window);
        if (rows.empty()) return {};
        std::vector<MatchMmrContext> ratings;
        HistoryRepository::GetMatchMmrContext(db, account, ratings, &window);
        const SeasonCalendar calendar(SeasonRepository::GetSeasons(db));
        Statement roster(db, R"(
            SELECT m.id, m.session_id, p.primary_id, p.name
            FROM Matches m
            JOIN MatchPlayers me ON me.id=(SELECT MIN(id) FROM MatchPlayers WHERE match_id=m.id AND primary_id=?1)
            LEFT JOIN MatchPlayers p ON p.match_id=m.id AND p.primary_id<>?1
              AND p.primary_id<>'' AND p.primary_id NOT LIKE 'Unknown|%'
              AND p.id=(SELECT MIN(id) FROM MatchPlayers WHERE match_id=m.id AND primary_id=p.primary_id)
              AND CASE WHEN me.team IN (0,1) AND p.team IN (0,1) THEN p.team=me.team
                       ELSE COALESCE(p.is_opponent,0)=COALESCE(me.is_opponent,0) END
            WHERE COALESCE(m.result_pending,0)=0 AND m.win IS NOT NULL
              AND CAST(strftime('%s',m.timestamp) AS INTEGER)>=?2
              AND CAST(strftime('%s',m.timestamp) AS INTEGER)<?3
              AND (?4<0 OR m.playlist_id=?4)
            ORDER BY m.timestamp, m.id, p.primary_id;
        )");
        roster.Bind(1, account);
        roster.Bind(2, window.startUnix);
        roster.Bind(3, window.endExclusive);
        roster.Bind(4, window.playlistId);
        bool hasRoster = roster.Step();
        std::vector<ProEngine::Match> matches;
        matches.reserve(rows.size());
        auto rating = ratings.begin();
        for (auto& row : rows) {
            auto& match = matches.emplace_back();
            if (const auto season = calendar.SeasonForTimestamp(row.timestampUnix)) match.season = season->season;
            if (rating != ratings.end() && rating->matchId == row.matchId) {
                match.mmr = std::move(*rating++);
                match.mmr.win = row.win;
            }
            if (hasRoster && roster.Get<int64_t>(0) == row.matchId) {
                match.sessionId = roster.Get<int64_t>(1);
                do {
                    if (!roster.IsNull(2)) match.teammates.push_back({roster.Get<std::string>(2), roster.Get<std::string>(3)});
                    hasRoster = roster.Step();
                } while (hasRoster && roster.Get<int64_t>(0) == row.matchId);
            }
            match.row = std::move(row);
        }
        return matches;
    }
}

ProEngine::CoachInput ProInputs::Coach(DatabaseManager& db, const std::string& primaryId, int64_t sessionId, int playlistId) {
    ProEngine::CoachInput input{primaryId, sessionId, playlistId};
    if (playlistId < 0) return input;
    auto read = db.ReadConnection();
    auto& conn = read.Get();
    Statement bounds(conn, R"(
        SELECT COALESCE(NULLIF(s.started_at,0), MIN(unixepoch(m.timestamp))), MAX(unixepoch(m.timestamp))
        FROM Sessions s JOIN Matches m ON m.session_id=s.id
        WHERE s.id=?1 AND s.account=?2 AND COALESCE(m.result_pending,0)=0 AND m.win IS NOT NULL;
    )");
    bounds.Bind(1, sessionId);
    bounds.Bind(2, primaryId);
    if (!bounds.Step() || bounds.IsNull(1)) return input;
    const auto start = bounds.Get<int64_t>(0);
    const AnalyticsWindow window{start - 30 * 86400, bounds.Get<int64_t>(1) + 1, playlistId};
    auto matches = History(conn, primaryId, window);
    for (auto& match : matches) {
        if (match.sessionId == sessionId)
            input.session.push_back(std::move(match));
        else if (match.row.timestampUnix < start)
            input.baseline.push_back(std::move(match));
    }
    return input;
}

ProEngine::TrendsInput ProInputs::Trends(DatabaseManager& db, const std::string& primaryId) {
    auto read = db.ReadConnection();
    return {primaryId, History(read.Get(), primaryId, {})};
}

ProEngine::DuoInput ProInputs::Duo(DatabaseManager& db, const std::string& primaryId) {
    auto read = db.ReadConnection();
    ProEngine::DuoInput input{primaryId, History(read.Get(), primaryId, {})};
    HistoryRepository::GetPeopleRecords(read.Get(), primaryId, input.people);
    return input;
}

ProEngine::WrappedInput ProInputs::Wrapped(DatabaseManager& db, const std::string& primaryId, int season) {
    auto read = db.ReadConnection();
    auto summaries = SeasonRepository::GetSeasonSummaries(read.Get(), primaryId);
    const auto it = std::find_if(summaries.begin(), summaries.end(), [season](const SeasonSummary& summary) {
        return summary.season.season == season;
    });
    if (it == summaries.end()) return {};
    auto matches = History(read.Get(), primaryId, {it->season.startsAt, it->endExclusive});
    return {primaryId, std::move(*it), std::move(matches)};
}
