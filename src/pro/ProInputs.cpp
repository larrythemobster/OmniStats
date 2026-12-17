#include "pro/ProInputs.hpp"

#include "core/state/SessionTypes.hpp"
#include "database/DatabaseManager.hpp"
#include "database/repository/HistoryRepository.hpp"
#include "database/repository/SeasonRepository.hpp"
#include "database/sqlite/Statement.hpp"

#include <algorithm>
#include <map>
#include <string_view>
#include <unordered_set>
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
            SELECT m.id, m.session_id, p.primary_id, p.name, m.match_guid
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
                if (!roster.IsNull(4)) match.matchGuid = roster.Get<std::string>(4);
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

ProEngine::CoachInput ProInputs::Coach(ProEngine::TrendsInput&& history, const SessionRecap& recap, int playlistId) {
    ProEngine::CoachInput input{std::move(history.primaryId), recap.id, playlistId};
    if (!recap.account.empty() && recap.account != input.primaryId) return input;
    // Live and freshly ended recaps may not have a Sessions row yet.
    const std::unordered_set<std::string_view> guids(recap.matchGuids.begin(), recap.matchGuids.end());
    const auto selected = [&](const ProEngine::Match& match) {
        if (recap.id > 0) return match.sessionId == recap.id;
        if (!guids.empty()) return guids.contains(match.matchGuid);
        return recap.startedAtUnix > 0 && match.row.timestampUnix >= recap.startedAtUnix &&
               match.row.timestampUnix <= recap.endedAtUnix;
    };
    std::map<int, int> counts;
    int64_t start = recap.startedAtUnix;
    for (const auto& m : history.matches) {
        if (m.row.playlistId < 0 || !selected(m)) continue;
        if (start == 0 || m.row.timestampUnix < start) start = m.row.timestampUnix;
        ++counts[m.row.playlistId];
    }
    if (counts.empty()) return input;
    for (const auto& [id, count] : counts)
        input.playlists.push_back(id);
    std::stable_sort(input.playlists.begin(), input.playlists.end(), [&](int a, int b) { return counts.at(a) > counts.at(b); });
    if (!counts.contains(playlistId)) input.playlistId = input.playlists.front();
    for (auto& m : history.matches) {
        if (m.row.playlistId != input.playlistId) continue;
        if (selected(m))
            input.session.push_back(std::move(m));
        else if (m.row.timestampUnix >= start - 30 * 86400 && m.row.timestampUnix < start)
            input.baseline.push_back(std::move(m));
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
