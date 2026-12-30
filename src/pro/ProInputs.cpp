#include "pro/ProInputs.hpp"

#include "core/state/SessionTypes.hpp"
#include "database/DatabaseManager.hpp"
#include "database/repository/HistoryRepository.hpp"
#include "database/repository/ProProgressRepository.hpp"
#include "database/repository/SeasonRepository.hpp"
#include "database/sqlite/Statement.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <map>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace {
    using database::repository::AnalyticsWindow;
    using database::repository::HistoryRepository;
    using database::repository::ProProgressRepository;
    using database::repository::SeasonRepository;
    using database::sqlite::Connection;
    using database::sqlite::Statement;

    constexpr int64_t kBaselineSeconds = 30 * 86400;
    // Recurring findings score up to 10 earlier sessions, each against its own previous 30 days.
    constexpr int64_t kEarlierSeconds = 150 * 86400;
    constexpr int kSavedReports = 30;
    constexpr int64_t kRoadmapSeconds = 90 * 86400;
    constexpr const char* kFreeCoachSetting = "free_coach_report|";

    struct IssuedReport {
        int64_t session = 0, sessionAt = 0, issuedAt = 0;
        int64_t playlist = -1;
    };

    IssuedReport ReadIssued(const std::string& text) {
        const auto j = nlohmann::json::parse(text, nullptr, false);
        IssuedReport issued;
        if (!j.is_object()) return issued;
        const auto read = [&](const char* key, int64_t& out) {
            if (const auto it = j.find(key); it != j.end() && it->is_number_integer()) out = it->get<int64_t>();
        };
        read("session", issued.session);
        read("session_at", issued.sessionAt);
        read("issued_at", issued.issuedAt);
        read("playlist", issued.playlist);
        return issued;
    }

    std::vector<ProEngine::Match> History(Connection& db, const std::string& account, const AnalyticsWindow& window,
                                          int* currentSeason = nullptr) {
        const SeasonCalendar calendar(SeasonRepository::GetSeasons(db));
        if (currentSeason) {
            if (const auto current = calendar.Current(std::time(nullptr))) *currentSeason = current->season.season;
        }
        auto rows = HistoryRepository::GetAnalysisHistory(db, account, window);
        if (rows.empty()) return {};
        std::vector<MatchMmrContext> ratings;
        HistoryRepository::GetMatchMmrContext(db, account, ratings, &window);
        Statement roster(db, R"(
            SELECT m.id, s.id, p.primary_id, p.name, m.match_guid, p.id,
                   p.primary_id<>'' AND p.primary_id NOT LIKE 'Unknown|%' AND
                   ((me.team IN (0,1) AND p.team IN (0,1)) OR (me.is_opponent IN (0,1) AND p.is_opponent IN (0,1)))
            FROM Matches m
            JOIN MatchPlayers me ON me.id=(SELECT MIN(id) FROM MatchPlayers WHERE match_id=m.id AND primary_id=?1)
            LEFT JOIN Sessions s ON s.id=m.session_id AND s.account=?1
            LEFT JOIN MatchPlayers p ON p.match_id=m.id AND p.primary_id IS NOT ?1
              AND p.id=(SELECT MIN(id) FROM MatchPlayers WHERE match_id=m.id AND primary_id IS p.primary_id)
              AND CASE WHEN me.team IN (0,1) AND p.team IN (0,1) THEN p.team=me.team
                       WHEN me.is_opponent IN (0,1) AND p.is_opponent IN (0,1) THEN p.is_opponent=me.is_opponent
                       ELSE 1 END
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
                    if (roster.Get<bool>(6))
                        match.teammates.push_back({roster.Get<std::string>(2), roster.Get<std::string>(3)});
                    else if (!roster.IsNull(5))
                        match.unknownLineup = true;
                    hasRoster = roster.Step();
                } while (hasRoster && roster.Get<int64_t>(0) == row.matchId);
            }
            match.row = std::move(row);
        }
        return matches;
    }
}

bool ProReportScope::Changed(const std::string& account, uint64_t historyRevision, int64_t checkedAtUnix, int64_t nowUnix) {
    const auto hour = nowUnix / 3600;
    if (m_revision == historyRevision && m_checkedAt == checkedAtUnix && m_hour == hour && m_account == account) return false;
    m_account = account;
    m_revision = historyRevision;
    m_checkedAt = checkedAtUnix;
    m_hour = hour;
    return true;
}

ProReports ProReports::Missing(const ProReports& displayed) const {
    return {.coach = coach == displayed.coach ? std::nullopt : coach,
            .duo = duo == displayed.duo ? std::nullopt : duo,
            .roadmap = roadmap == displayed.roadmap ? std::nullopt : roadmap,
            .wrapped = wrapped == displayed.wrapped ? std::nullopt : wrapped,
            .challenges = challenges && !displayed.challenges,
            .trends = trends && !displayed.trends};
}

ProEngine::ReviewInput ProInputs::Review(const MatchDetail& detail, const std::string& account) {
    if (!detail.analytics || account.empty() || account != detail.accountPrimaryId) return {};
    const auto* player = detail.analytics->FindPlayer(account);
    int team = player ? player->team : -1;
    if (team == -1) {
        for (const auto* roster : {&detail.ourTeam, &detail.theirTeam})
            for (const auto& p : *roster)
                if (p.primaryId == account) team = p.team;
    }
    return {&*detail.analytics, detail.events, account, team};
}

static std::filesystem::path ReplayOnThisPc(const std::string& path) {
    // Imported history may contain paths from another machine. Never probe network shares.
    if (path.size() < 3 || path[1] != ':' || path.find('"') != std::string::npos || path.find('\0') != std::string::npos) return {};
    std::filesystem::path file(std::u8string_view(reinterpret_cast<const char8_t*>(path.data()), path.size()));
    if (!file.is_absolute() || _wcsicmp(file.extension().c_str(), L".replay") != 0) return {};
    std::error_code error;
    return std::filesystem::is_regular_file(file, error) ? file : std::filesystem::path{};
}

std::wstring ProInputs::LocalReplay(DatabaseManager& db, const std::string& matchGuid) {
    if (matchGuid.empty()) return {};
    std::vector<std::string> paths;
    // Files are checked after the read connection closes.
    {
        auto read = db.ReadConnection();
        Statement files(read.Get(), "SELECT file_path FROM ReplayUploads WHERE match_guid = ?1 COLLATE NOCASE ORDER BY id DESC;");
        files.Bind(1, matchGuid);
        while (files.Step())
            paths.push_back(files.Get<std::string>(0));
    }
    for (const auto& path : paths)
        if (auto file = ReplayOnThisPc(path); !file.empty()) return file.wstring();
    return {};
}

ProEngine::CoachInput ProInputs::Coach(const ProEngine::TrendsInput& history, const SessionRecap& recap, int playlistId) {
    ProEngine::CoachInput input{history.primaryId, recap.id, playlistId};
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
    input.session.reserve(counts.at(input.playlistId));
    for (const auto& m : history.matches) {
        if (m.row.playlistId != input.playlistId) continue;
        if (selected(m))
            input.session.push_back(m);
        else if (m.row.timestampUnix >= start - kBaselineSeconds && m.row.timestampUnix < start)
            input.baseline.push_back(m);
        else if (m.row.timestampUnix >= start - kEarlierSeconds && m.row.timestampUnix < start)
            input.earlier.push_back(m);
    }
    return input;
}

FreeCoachReport ProInputs::FreeCoach(DatabaseManager& db, const EntitlementSnapshot& entitlement, const std::string& primaryId, int64_t nowUnix) {
    FreeCoachReport out;
    if (primaryId.empty()) return out;
    const std::string setting = kFreeCoachSetting + primaryId;
    auto issued = ReadIssued(db.GetSetting(setting));
    // A clock that moved backwards must not hold the next report.
    if (issued.issuedAt > nowUnix) issued = {};
    ProEngine::TrendsInput history{.primaryId = primaryId};
    {
        auto read = db.ReadConnection();
        // An issued session can be two weeks old, and its baseline reaches 30 days further back.
        history.matches = History(read.Get(), primaryId, {nowUnix - 2 * ProEngine::WeekSeconds - kBaselineSeconds - 86400, nowUnix + 1});
    }
    std::map<int64_t, int64_t> ended;
    for (const auto& m : history.matches)
        if (m.sessionId > 0) ended[m.sessionId] = m.row.timestampUnix;
    if (issued.issuedAt > 0 && nowUnix < issued.issuedAt + ProEngine::WeekSeconds) {
        out.nextAtUnix = issued.issuedAt + ProEngine::WeekSeconds;
        if (!ended.contains(issued.session)) return out;
        const auto input = Coach(history, {.id = issued.session}, static_cast<int>(issued.playlist));
        // Older clients issued only the most-played playlist and didn't store its id.
        if (issued.playlist >= 0 && issued.playlist != input.playlistId) return out;
        out.report = ProEngine::BuildFreeCoachReport(entitlement, input);
        if (!out.report.findings.empty()) {
            out.sessionAtUnix = issued.sessionAt;
            out.sessionId = issued.session;
            out.playlistId = input.playlistId;
        }
        return out;
    }
    std::vector<std::pair<int64_t, int64_t>> sessions;
    for (const auto& [id, at] : ended)
        if (id != issued.session && at > issued.sessionAt && at >= nowUnix - ProEngine::WeekSeconds) sessions.emplace_back(at, id);
    std::ranges::sort(sessions, std::greater{});
    for (const auto& [at, id] : sessions) {
        const auto first = Coach(history, {.id = id}, -1);
        for (int playlist : first.playlists) {
            if (playlist == first.playlistId)
                out.report = ProEngine::BuildFreeCoachReport(entitlement, first);
            else
                out.report = ProEngine::BuildFreeCoachReport(entitlement, Coach(history, {.id = id}, playlist));
            if (out.report.locked) return out;
            if (id == sessions.front().second) {
                const auto missing = [](int games, int baseline) {
                    return std::max(0, ProEngine::CoachReport::MinSessionGames - games) +
                           std::max(0, ProEngine::CoachReport::MinBaselineGames - baseline);
                };
                if (!out.hasSession || missing(out.report.sessionMatches, out.report.baselineMatches) < missing(out.sessionMatches, out.baselineMatches)) {
                    out.hasSession = true;
                    out.sessionId = id;
                    out.playlistId = playlist;
                    out.sessionMatches = out.report.sessionMatches;
                    out.baselineMatches = out.report.baselineMatches;
                }
            }
            if (out.report.findings.empty()) continue;
            const nlohmann::json saved{{"session", id}, {"session_at", at}, {"issued_at", nowUnix}, {"playlist", playlist}};
            if (!db.SetSetting(setting, saved.dump())) return {};
            out.sessionAtUnix = at;
            out.sessionId = id;
            out.playlistId = playlist;
            out.nextAtUnix = nowUnix + ProEngine::WeekSeconds;
            return out;
        }
    }
    out.report = {};
    return out;
}

ReplayCoverage ProInputs::Replays(DatabaseManager& db, const std::string& primaryId) {
    auto read = db.ReadConnection();
    Statement count(read.Get(), R"(
        SELECT COUNT(*), COALESCE(SUM(instr(ma.data,'"plays":{')>0),0)
        FROM Matches m LEFT JOIN MatchAnalytics ma ON ma.match_id=m.id
        WHERE m.playlist_id IN (10,11,13) AND COALESCE(m.result_pending,0)=0 AND m.win IS NOT NULL
          AND m.timestamp>=datetime('now','-30 days')
          AND EXISTS(SELECT 1 FROM MatchPlayers WHERE match_id=m.id AND primary_id=?1);
    )");
    count.Bind(1, primaryId);
    if (!count.Step()) return {};
    return {count.Get<int>(0), count.Get<int>(1)};
}

void ProInputs::LoadWeeklyHistory(DatabaseManager& db, ProEngine::TrendsInput& input) {
    auto read = db.ReadConnection();
    const auto since = input.nowUnix - ProEngine::WeekSeconds;
    input.weekly.saved = ProProgressRepository::ListCoachingReports(read.Get(), input.primaryId, -1, INT_MAX, since);
    input.weekly.challenges = ProProgressRepository::ListChallenges(read.Get(), input.primaryId, INT_MAX, since);
}

void ProInputs::LoadCoachingHistory(DatabaseManager& db, ProEngine::CoachInput& input) {
    if (input.session.empty()) return;
    auto read = db.ReadConnection();
    input.saved = ProProgressRepository::ListCoachingReports(read.Get(), input.primaryId, input.playlistId, kSavedReports);
}

std::optional<ProProgress::CoachingReport> ProInputs::CoachingRecord(const ProEngine::CoachInput& input, const ProEngine::CoachReport& report) {
    if (report.locked || input.session.empty() || !report.progress.empty() || report.sessionMatches == 0) return std::nullopt;
    const auto [first, last] = std::minmax_element(input.session.begin(), input.session.end(), [](const auto& a, const auto& b) {
        return a.row.timestampUnix != b.row.timestampUnix ? a.row.timestampUnix < b.row.timestampUnix : a.row.matchId < b.row.matchId;
    });
    ProProgress::CoachingReport saved{.account = input.primaryId,
                                      .playlistId = input.playlistId,
                                      .firstMatchId = first->row.matchId,
                                      .lastMatchAtUnix = last->row.timestampUnix,
                                      .sessionMatches = report.sessionMatches,
                                      .baselineMatches = report.baselineMatches};
    for (const auto& f : report.findings)
        saved.findings.push_back({f.id, static_cast<int>(f.kind), f.severity, f.value, f.baseline, f.sampleMatches, f.baselineMatches,
                                  f.practice});
    return saved;
}

bool ProInputs::SaveShownCoaching(DatabaseManager& db, ProProgress::CoachingReport saved, int64_t shownAtUnix) {
    if (shownAtUnix <= 0) return false;
    saved.savedAtUnix = std::time(nullptr);
    saved.goalShownAtUnix = shownAtUnix;
    auto lock = db.LockWriter();
    if (!db.m_db.IsOpen()) return false;
    try {
        // A report opened for an older session was never shown when it mattered, so it is not history.
        Statement newer(db.m_db, R"(
            SELECT EXISTS(SELECT 1 FROM Matches m JOIN MatchPlayers p ON p.match_id=m.id AND p.primary_id=?1
                          WHERE m.playlist_id=?2 AND COALESCE(m.result_pending,0)=0 AND m.win IS NOT NULL
                            AND CAST(strftime('%s',m.timestamp) AS INTEGER)>?3);
        )");
        newer.Bind(1, saved.account);
        newer.Bind(2, saved.playlistId);
        newer.Bind(3, saved.lastMatchAtUnix);
        if (newer.Step() && newer.Get<bool>(0)) return false;
    } catch (const database::sqlite::SqliteError&) {
        return false;
    }
    return ProProgressRepository::SaveCoachingReport(db.m_db, saved);
}

std::optional<ProChallengeState> ProInputs::SyncChallenge(DatabaseManager& db, const std::string& primaryId) {
    std::optional<ProProgress::Challenge> active;
    std::vector<ProEngine::Match> played;
    {
        auto read = db.ReadConnection();
        active = ProProgressRepository::GetActiveChallenge(read.Get(), primaryId);
        if (!active) return std::nullopt;
        played = History(read.Get(), primaryId, {active->startedAtUnix + 1, INT64_MAX, active->playlistId});
    }
    ProChallengeState state{.challenge = std::move(*active)};
    const int64_t now = std::time(nullptr);
    auto lock = db.LockWriter();
    if (!db.m_db.IsOpen()) return std::nullopt;
    // Oldest first, so the first measured games fill the challenge.
    for (const auto& match : played)
        if (const auto scored = ProEngine::ScoreChallengeMatch(state.challenge, match, primaryId, now))
            state.recorded += ProProgressRepository::RecordChallengeMatch(db.m_db, *scored);
    state.matches = ProProgressRepository::ListChallengeMatches(db.m_db, state.challenge.id);
    state.progress = ProEngine::EvaluateChallenge(state.challenge, state.matches);
    if (state.progress.status != ProProgress::ChallengeStatus::Active &&
        ProProgressRepository::FinishChallenge(db.m_db, state.challenge.id, state.progress.status, now)) {
        state.challenge.status = state.progress.status;
        state.challenge.endedAtUnix = now;
    }
    return state;
}

ProEngine::ChallengePlan ProInputs::StartChallenge(DatabaseManager& db, const EntitlementSnapshot& entitlement, const std::string& primaryId,
                                                   const std::string& findingId, int playlistId, int games) {
    if (const auto current = SyncChallenge(db, primaryId); current && current->challenge.status == ProProgress::ChallengeStatus::Active)
        return {.unavailableReason = "Finish or cancel your current challenge first."};
    const int64_t now = std::time(nullptr);
    ProEngine::ChallengeInput input{.primaryId = primaryId, .findingId = findingId, .playlistId = playlistId, .games = games, .nowUnix = now};
    {
        auto read = db.ReadConnection();
        input.history = History(read.Get(), primaryId, {now - kBaselineSeconds, now, playlistId});
    }
    auto plan = ProEngine::PlanChallenge(entitlement, input);
    if (!plan.challenge) return plan;
    auto lock = db.LockWriter();
    const auto id = db.m_db.IsOpen() ? ProProgressRepository::StartChallenge(db.m_db, *plan.challenge) : std::nullopt;
    if (!id) return {.label = std::move(plan.label), .unavailableReason = "The challenge couldn't be saved."};
    plan.challenge->id = *id;
    return plan;
}

bool ProInputs::CancelChallenge(DatabaseManager& db, const std::string& primaryId) {
    auto lock = db.LockWriter();
    if (!db.m_db.IsOpen()) return false;
    const auto active = ProProgressRepository::GetActiveChallenge(db.m_db, primaryId);
    return active && ProProgressRepository::FinishChallenge(db.m_db, active->id, ProProgress::ChallengeStatus::Cancelled, std::time(nullptr));
}

ProEngine::RoadmapInput ProInputs::Roadmap(DatabaseManager& db, const std::string& primaryId, int playlistId,
                                           const std::vector<ProEngine::Match>& matches) {
    ProEngine::RoadmapInput input{.primaryId = primaryId, .playlistId = playlistId, .nowUnix = std::time(nullptr)};
    for (const auto& m : matches)
        if (m.row.playlistId == playlistId) input.matches.push_back(m);
    auto read = db.ReadConnection();
    if (const auto goal = ProProgressRepository::GetRankGoal(read.Get(), primaryId, playlistId)) input.targetTier = goal->targetTier;
    input.saved = ProProgressRepository::ListCoachingReports(read.Get(), primaryId, playlistId, kSavedReports);
    return input;
}

int ProInputs::DefaultRoadmapPlaylist(const std::vector<ProEngine::Match>& matches) {
    constexpr int kRoadmapPlaylists[] = {10, 11, 13};
    const int64_t since = std::time(nullptr) - kRoadmapSeconds;
    std::map<int, int> counts;
    for (const auto& m : matches)
        if (m.row.timestampUnix >= since && std::ranges::find(kRoadmapPlaylists, m.row.playlistId) != std::end(kRoadmapPlaylists))
            ++counts[m.row.playlistId];
    int best = 11, most = 0;
    for (const auto& [id, count] : counts)
        if (count > most) best = id, most = count;
    return best;
}

bool ProInputs::SetRankGoal(DatabaseManager& db, const std::string& primaryId, int playlistId, int targetTier) {
    auto lock = db.LockWriter();
    if (!db.m_db.IsOpen()) return false;
    if (targetTier <= 0) return ProProgressRepository::ClearRankGoal(db.m_db, primaryId, playlistId);
    return ProProgressRepository::SetRankGoal(db.m_db, {.account = primaryId, .playlistId = playlistId, .targetTier = targetTier, .updatedAtUnix = static_cast<int64_t>(std::time(nullptr))});
}

std::vector<ProChallengeState> ProInputs::PastChallenges(DatabaseManager& db, const std::string& primaryId, int limit) {
    auto read = db.ReadConnection();
    std::vector<ProChallengeState> out;
    for (auto& challenge : ProProgressRepository::ListChallenges(read.Get(), primaryId, limit + 1)) {
        if (challenge.status == ProProgress::ChallengeStatus::Active) continue;
        if (static_cast<int>(out.size()) == limit) break;
        auto& state = out.emplace_back(ProChallengeState{.challenge = std::move(challenge)});
        state.matches = ProProgressRepository::ListChallengeMatches(read.Get(), state.challenge.id);
        state.progress = ProEngine::EvaluateChallenge(state.challenge, state.matches);
    }
    return out;
}

ProEngine::TrendsInput ProInputs::Trends(DatabaseManager& db, const std::string& primaryId) {
    auto read = db.ReadConnection();
    return {primaryId, History(read.Get(), primaryId, {})};
}

ProEngine::FieldMapsInput ProInputs::FieldMaps(DatabaseManager& db, const std::string& primaryId, int playlistId, int days) {
    const int64_t now = std::time(nullptr);
    struct SavedReplay {
        int64_t matchId;
        std::string guid, path;
    };
    std::vector<SavedReplay> saved;
    ProEngine::FieldMapsInput input{primaryId, playlistId, days, now};
    {
        auto read = db.ReadConnection();
        input.matches = HistoryRepository::GetAnalysisHistory(read.Get(), primaryId, {now - days * 86400LL, now + 1, playlistId, true});
        Statement files(read.Get(), R"(
            SELECT m.id, m.match_guid, r.file_path FROM ReplayUploads r JOIN Matches m ON m.match_guid = r.match_guid COLLATE NOCASE
            WHERE r.match_guid <> '' AND m.playlist_id = ?1 AND m.timestamp >= datetime(?2,'unixepoch');
        )");
        files.Bind(1, playlistId);
        files.Bind(2, now - days * 86400LL);
        while (files.Step())
            saved.push_back({files.Get<int64_t>(0), files.Get<std::string>(1), files.Get<std::string>(2)});
    }
    for (auto& replay : saved)
        if (!ReplayOnThisPc(replay.path).empty()) input.replays.emplace(replay.matchId, std::move(replay.guid));
    return input;
}

ProEngine::DuoInput ProInputs::Duo(DatabaseManager& db, const std::string& primaryId) {
    auto read = db.ReadConnection();
    ProEngine::DuoInput input{primaryId};
    input.matches = History(read.Get(), primaryId, {}, &input.currentSeason);
    return input;
}

ProEngine::WrappedInput ProInputs::Wrapped(DatabaseManager& db, const ProEngine::DuoInput& history, int season) {
    auto summaries = SeasonRepository::GetSeasonSummaries(db.ReadConnection().Get(), history.primaryId);
    const auto it = std::find_if(summaries.begin(), summaries.end(), [season](const SeasonSummary& summary) {
        return summary.season.season == season;
    });
    if (it == summaries.end()) return {};
    const auto time = [](const ProEngine::Match& match) { return match.row.timestampUnix; };
    const auto first = std::ranges::lower_bound(history.matches, it->season.startsAt, {}, time);
    const auto last = std::ranges::lower_bound(first, history.matches.end(), it->endExclusive, {}, time);
    return {history.primaryId, std::move(*it), {first, last}};
}
