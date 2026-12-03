#include "DatabaseManager.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "core/state/SessionState.hpp"
#include "DatabaseDetail.hpp"
#include "core/config/Config.hpp"
#include "database/repository/HistoryRepository.hpp"
#include "database/repository/MatchRepository.hpp"
#include "database/repository/Migrations.hpp"
#include "database/repository/DejaVuImporter.hpp"
#include "database/repository/PlayerNotesRepository.hpp"
#include "database/repository/ReplayRepository.hpp"
#include "database/repository/SeasonRepository.hpp"
#include "database/repository/SessionRepository.hpp"
#include "database/repository/TrackedAccountsRepository.hpp"
#include "database/repository/TransferService.hpp"
#include "database/sqlite/Statement.hpp"
#include "database/sqlite/Transaction.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "network/mmr/MmrService.hpp"
#include "network/telemetry/TelemetryManager.hpp"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <limits>
#include <utility>
namespace repository = database::repository;
namespace sqlite = database::sqlite;

namespace {
    bool IsRankedObservation(const TrackedAccounts::PlaylistRank& rank, std::string_view playlist) {
        return rank.mmr && *rank.mmr > 0 && playlist != "casual" && playlist != "t" &&
               TrackedAccounts::IsSupportedPlaylistKey(playlist);
    }
}

DatabaseManager::DatabaseManager(std::shared_ptr<SessionState> state, DatabaseHooks hooks)
    : m_state(std::move(state)), m_hooks(std::move(hooks)),
      m_accountStats(m_jobQueue, "account_stats", [this](const AccountStatsKey& key) {
          auto read = ReadConnection();
          return repository::HistoryRepository::LoadAccountStats(read.Get(), key.account);
      }),
      m_detailedStatsSummary(m_jobQueue, "detailed_stats_summary", [this](const DetailedStatsSummaryKey&) {
          return GetDetailedStatsSummary();
      }),
      m_tournamentBracket(m_jobQueue, "tournament_bracket", [this](const TournamentBracketKey& key) {
          auto read = ReadConnection();
          return repository::HistoryRepository::GetTournamentBracketResult(
              read.Get(), key.account, key.startUnix, key.secondChanceUnix, key.observedMatchGuid);
      }),
      m_seasonSummaries(m_jobQueue, "season_summaries", [this](const SeasonSummariesKey& key) {
          auto read = ReadConnection();
          return repository::SeasonRepository::GetSeasonSummaries(read.Get(), key.account);
      }) {}

DatabaseManager::~DatabaseManager() {
    m_jobQueue.StopAndDrain();

    m_readerPool.Shutdown();

    auto lock = LockWriter();
    m_db.Close();
}

bool DatabaseManager::Initialize(const std::string& dbPath) {
    auto lock = LockWriter();
    m_dbPath = dbPath;
    m_initializationError.clear();

    try {
        m_db = database::sqlite::Connection::Open(dbPath);
    } catch (const std::exception& e) {
        m_initializationError = std::string("The database file could not be opened: ") + e.what();
        std::cerr << "[Database] Failed to open SQLite database: " << e.what() << "\n";
        return false;
    }

    m_db.BusyTimeout(5000);

    try {
        database::sqlite::Statement probe(m_db, "SELECT COUNT(*) FROM sqlite_master;");
        (void)probe.Step();
    } catch (const std::exception& e) {
        m_initializationError = "The database file is damaged or is not an OmniStats database.";
        std::cerr << "[Database] Database file is unreadable: " << e.what() << "\n";
        m_db.Close();
        return false;
    }

    std::string foreignKeyFailure;
    if (repository::Migrations::RepairForeignKeyViolations(m_db, dbPath, foreignKeyFailure)) {
        try {
            m_db.Execute("PRAGMA foreign_keys = ON;");
            database::sqlite::Statement enabled(m_db, "PRAGMA foreign_keys;");
            if (!enabled.Step() || enabled.Get<int>(0) != 1) foreignKeyFailure = "Cannot enable foreign-key enforcement.";
        } catch (const std::exception& e) {
            foreignKeyFailure = std::string("Cannot enable foreign-key enforcement: ") + e.what();
        }
    }
    if (!foreignKeyFailure.empty()) {
        m_initializationError = foreignKeyFailure;
        std::cerr << "[Database] " << foreignKeyFailure << "\n";
        m_db.Close();
        return false;
    }

    try {
        m_db.Execute("PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;");
    } catch (const std::exception& e) {
        std::cerr << "[Database] Failed to enable WAL mode: " << e.what() << "\n";
    }

    if (!repository::Migrations::Migrate(m_db, dbPath)) {
        m_initializationError = "The database could not be upgraded to this version of OmniStats.";
        m_db.Close();
        return false;
    }
    m_schemaUpgradeIncomplete = m_db.UserVersion() < repository::Migrations::LatestVersion();
    m_hasStatsTables = repository::Migrations::HasStatsTables(m_db);
    repository::Migrations::RepairArenaNames(m_db);

    if (repository::SessionRepository::HasUnlinkedMatches(m_db)) {
        m_backfillPending.store(true, std::memory_order_release);
        (void)m_jobQueue.Enqueue([this]() {
            BackfillSessions(500);
        },
                                 DbJobPriority::Coalescable, "sessions_backfill");
    }

    if (!DatabaseDetail::IsInMemoryDbPath(dbPath)) {
        m_readerPool.Initialize(dbPath, 3);
    }

    return true;
}

void DatabaseManager::SaveMatch(const MatchSaveSnapshot& snapshot) {
    std::shared_ptr<TelemetryManager> telemetry;
    {
        auto lock = LockWriter();
        using Outcome = repository::MatchRepository::SaveOutcome;
        const auto outcome = repository::MatchRepository::SaveMatch(m_db, snapshot, m_hasStatsTables);
        if (outcome == Outcome::Inserted) {
            telemetry = m_telemetry;
            if (!snapshot.resultPending) {
                const auto* playlist = PlaylistMetadata::Find(snapshot.playlistId);
                const bool affectsSeason = !PlaylistMetadata::HasAuthoritativeId(snapshot.playlistId) ||
                                           (playlist && playlist->playlistClass == PlaylistMetadata::PlaylistClass::Ranked);
                for (const auto& [id, player] : snapshot.roster) {
                    if (player.primaryId.empty()) continue;
                    m_accountStats.Invalidate(player.primaryId);
                    if (affectsSeason) m_seasonSummaries.Invalidate(player.primaryId);
                }
            }
        } else if (outcome == Outcome::Confirmed) {
            // Confirmation uses the original saved roster, which can differ from this snapshot.
            m_accountStats.InvalidateAll();
        }
        if (outcome == Outcome::Confirmed || outcome == Outcome::Removed) {
            m_seasonSummaries.InvalidateAll();
        }
        if (outcome == Outcome::Inserted || outcome == Outcome::Confirmed || outcome == Outcome::Removed) {
            if (m_hasStatsTables) m_detailedStatsSummary.InvalidateAll();
            m_tournamentBracket.InvalidateAll();
        }
    }
    if (telemetry) {
        try {
            telemetry->RecordMatchTracked();
        } catch (const std::exception& e) {
            std::cerr << "[Database] Failed to record tracked match telemetry: " << e.what() << "\n";
        }
    }
}

void DatabaseManager::RefreshSavedMatchHistory(const std::string& primaryId, int limit) {
    if (!m_state) return;
    const int rowLimit = std::clamp(limit, 10, kPreviousGamesMaxLimit);
    if (const auto requestId = m_state->history.RecentMatchesRefreshRequest(primaryId, rowLimit, !primaryId.empty() && LiveAccount() == primaryId)) {
        std::vector<SessionMatchSummary> matches;
        GetRecentMatchHistory(primaryId, matches, rowLimit);
        m_state->history.PublishRecentMatches(*requestId, std::move(matches));
    }
    RefreshLifetimeMmrSync(primaryId);
}

void DatabaseManager::AsyncSaveMatch(MatchSaveSnapshot snapshot) {
    if (!m_jobQueue.Enqueue([this, snap = std::move(snapshot)]() {
            SaveMatch(snap);
            ConfigData conf = Config::Read();
            std::string primaryId = snap.myPrimaryId.empty() ? conf.last_primary_id : snap.myPrimaryId;
            RefreshSavedMatchHistory(primaryId, conf.previous_games_limit);
        },
                            DbJobPriority::Critical)) {
        std::cerr << "[Database] Failed to enqueue match save during shutdown.\n";
    }
}

bool DatabaseManager::UpdateMatchPlayerMmr(const std::string& matchGuid, const std::string& primaryId, int mmr, bool estimated) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) return false;
    const bool updated = repository::MatchRepository::UpdateMatchPlayerMmr(m_db, matchGuid, primaryId, mmr, estimated);
    if (updated) m_seasonSummaries.Invalidate(primaryId);
    return updated;
}

void DatabaseManager::AsyncUpdateMatchPlayerMmr(std::string matchGuid, std::string primaryId, int mmr, bool estimated) {
    if (matchGuid.empty() || primaryId.empty() || mmr <= 0) return;

    (void)m_jobQueue.Enqueue([this,
                              matchGuid = std::move(matchGuid),
                              primaryId = std::move(primaryId),
                              mmr,
                              estimated]() {
        if (!UpdateMatchPlayerMmr(matchGuid, primaryId, mmr, estimated)) {
            std::cout << "[Database] Post-match MMR update found no saved row for match GUID.\n";
            return;
        }

        ConfigData conf = Config::Read();
        RefreshSavedMatchHistory(primaryId, conf.previous_games_limit);
    },
                             DbJobPriority::Critical);
}

std::string DatabaseManager::LiveAccount() const {
    const auto live = m_state && m_state->liveMatch ? m_state->liveMatch->GetSnapshot() : nullptr;
    return live ? live->myPrimaryId : std::string{};
}

void DatabaseManager::RefreshInsightSessions() {
    if (!m_state) return;
    const auto snap = m_state->insights.GetSnapshot();
    if (snap && snap->loaded && !snap->primaryId.empty()) {
        m_state->insights.UpdateSessions(snap->primaryId, ListSessions(snap->primaryId, 0, 200));
    }
}

int64_t DatabaseManager::SaveSession(const SessionRecap& recap) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) return 0;
    return repository::SessionRepository::SaveSession(m_db, recap, &m_sessionIdByGeneration, LiveAccount());
}

void DatabaseManager::AsyncSaveSession(SessionRecap recap) {
    (void)m_jobQueue.Enqueue([this, r = std::move(recap)]() {
        const int64_t id = SaveSession(r);
        if (id > 0) RefreshInsightSessions();
    },
                             DbJobPriority::Critical);
}

bool DatabaseManager::UpdateSession(const SessionRecap& recap) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) return false;
    return repository::SessionRepository::UpdateSession(m_db, recap, &m_sessionIdByGeneration, LiveAccount());
}

void DatabaseManager::AsyncUpdateSession(SessionRecap recap) {
    (void)m_jobQueue.Enqueue([this, r = std::move(recap)]() {
        if (UpdateSession(r)) RefreshInsightSessions();
    },
                             DbJobPriority::Critical);
}

int DatabaseManager::BackfillSessions(int chunkSize) {
    int totalCreated = 0;
    while (true) {
        bool moreRemaining = false;
        int linked = 0;
        std::string preferredAccount;
        std::vector<std::string> activeSessionGuids;
        if (m_state && m_state->liveMatch) {
            auto liveSnap = m_state->liveMatch->GetSnapshot();
            if (liveSnap) {
                preferredAccount = liveSnap->myPrimaryId;
                if (liveSnap->sessionTotals.wins + liveSnap->sessionTotals.losses > 0) {
                    activeSessionGuids = liveSnap->sessionMatchGuids;
                }
            }
        }
        if (preferredAccount.empty()) {
            preferredAccount = Config::Read().last_primary_id;
        }

        {
            auto lock = LockWriter();
            totalCreated += repository::SessionRepository::BackfillSessionsChunk(
                m_db, chunkSize, moreRemaining, linked, preferredAccount, activeSessionGuids);
        }
        if (!moreRemaining || linked == 0) {
            m_backfillPending.store(false, std::memory_order_release);
            break;
        }
    }
    return totalCreated;
}

void DatabaseManager::PrepareSessionsForRead(const std::string& account) {
    if (m_backfillPending.load(std::memory_order_acquire)) {
        BackfillSessions(500);
    }
    if (account.empty()) return;

    bool shouldBackfillAccount = false;
    bool liveOrEndedInMemory = false;
    if (m_state && m_state->liveMatch) {
        auto liveSnap = m_state->liveMatch->GetSnapshot();
        if (liveSnap) {
            liveOrEndedInMemory =
                (liveSnap->sessionTotals.wins + liveSnap->sessionTotals.losses > 0) ||
                liveSnap->lastSessionRecap.valid ||
                liveSnap->inMatch;
        }
    }
    if (!liveOrEndedInMemory) {
        auto read = ReadConnection(false);
        if (read.IsValid()) {
            shouldBackfillAccount = repository::SessionRepository::HasUnlinkedMatches(read.Get(), account);
        }
    }
    if (shouldBackfillAccount) {
        BackfillSessions(500);
    }
}

std::vector<SessionRecap> DatabaseManager::ListSessions(const std::string& account, int offset, int limit) {
    PrepareSessionsForRead(account);
    if (account.empty()) return {};

    auto read = ReadConnection();
    return repository::SessionRepository::ListSessions(read.Get(), account, offset, limit);
}

SessionRecap DatabaseManager::GetSession(int64_t id) {
    if (m_backfillPending.load(std::memory_order_acquire)) {
        BackfillSessions(500);
    }
    if (id <= 0) return {};

    auto read = ReadConnection();
    return repository::SessionRepository::GetSession(read.Get(), id);
}

void DatabaseManager::GetLifetimeMmrHistory(const std::string& primaryId, const std::string& playlist, std::vector<int64_t>& outX, std::vector<float>& outY, std::vector<bool>* estimated) {
    auto read = ReadConnection();
    repository::HistoryRepository::GetLifetimeMmrHistory(read.Get(), primaryId, playlist, outX, outY, estimated);
}

void DatabaseManager::RefreshLifetimeMmrSync(const std::string& primaryId) {
    if (!m_state || primaryId.empty()) return;
    const auto live = m_state->liveMatch ? m_state->liveMatch->GetSnapshot() : nullptr;
    if (live && !live->myPrimaryId.empty()) {
        if (primaryId != live->myPrimaryId) return;
    } else if (primaryId != Config::Read().last_primary_id) {
        return;
    }

    const auto playlist = MmrCategoryToString(m_state->ui.graphMmrCategory.load());
    const auto requestId = m_state->history.LifetimeMmrRefreshRequest(primaryId, playlist);
    if (!requestId) return;

    std::vector<int64_t> x;
    std::vector<float> y;
    std::vector<bool> estimated;
    GetLifetimeMmrHistory(primaryId, playlist, x, y, &estimated);
    m_state->history.PublishLifetimeMmr(*requestId, std::move(x), std::move(y), std::move(estimated));
}

bool DatabaseManager::AsyncGetLifetimeMmrHistory(const std::string& primaryId, const std::string& playlist, bool refreshOnly) {
    if (primaryId.empty()) return false;
    std::string pid = primaryId;
    std::string pl = playlist;

    if (m_hooks.onAsyncGetLifetimeMmr) {
        m_hooks.onAsyncGetLifetimeMmr(pid, pl);
    }

    if (!m_state) return false;
    const auto request = refreshOnly ? m_state->history.LifetimeMmrRefreshRequest(pid, pl)
                                     : std::optional<uint64_t>(m_state->history.RequestLifetimeMmr(pid, pl));
    if (!request) return false;
    const auto requestId = *request;
    return m_jobQueue.Enqueue([this, pid, pl, requestId]() {
        std::vector<int64_t> tempX;
        std::vector<float> tempY;
        std::vector<bool> estimated;
        GetLifetimeMmrHistory(pid, pl, tempX, tempY, &estimated);
        m_state->history.PublishLifetimeMmr(requestId, std::move(tempX), std::move(tempY), std::move(estimated));
    },
                              DbJobPriority::Coalescable, "lifetime:" + std::to_string(requestId));
}

void DatabaseManager::GetRecentMatchHistory(const std::string& primaryId, std::vector<SessionMatchSummary>& outMatches, int limit) {
    auto read = ReadConnection();
    repository::HistoryRepository::GetRecentMatchHistory(read.Get(), primaryId, outMatches, limit);
}

bool DatabaseManager::AsyncGetRecentMatchHistory(const std::string& primaryId, int limit) {
    if (!m_state) return false;
    const int rowLimit = std::clamp(limit, 10, kPreviousGamesMaxLimit);
    const auto requestId = m_state->history.RequestRecentMatches(primaryId, rowLimit);
    return m_jobQueue.Enqueue([this, pid = primaryId, rowLimit, requestId]() {
        std::vector<SessionMatchSummary> matches;
        GetRecentMatchHistory(pid, matches, rowLimit);
        m_state->history.PublishRecentMatches(requestId, std::move(matches));
    },
                              DbJobPriority::Coalescable, "recent_matches:" + std::to_string(requestId));
}

std::optional<PersonRecord> DatabaseManager::GetPlayerEncounterRecord(const std::string& account, const std::string& primaryId) {
    auto read = ReadConnection();
    return repository::HistoryRepository::GetPlayerEncounterRecord(read.Get(), account, primaryId);
}

void DatabaseManager::AsyncGetPlayerEncounterRecord(const std::string& primaryId) {
    if (primaryId.empty() || !m_state) return;
    std::string pid = primaryId;
    (void)m_jobQueue.Enqueue([this, pid]() {
        if (!m_state || !m_state->liveMatch) return;
        auto liveSnap = m_state->liveMatch->GetSnapshot();
        const std::string account = liveSnap ? liveSnap->myPrimaryId : std::string{};
        if (account.empty() || account == pid) return;
        const auto record = GetPlayerEncounterRecord(account, pid);
        if (!record) return;
        m_state->liveMatch->UpdatePlayerLifetimeData(account, pid, record->winsWith, record->lossesWith, record->winsAgainst, record->lossesAgainst);
    });
}

void DatabaseManager::GetPeopleRecords(const std::string& primaryId, std::vector<PersonRecord>& outPeople) {
    auto read = ReadConnection();
    repository::HistoryRepository::GetPeopleRecords(read.Get(), primaryId, outPeople);
}

void DatabaseManager::GetMatchOutcomes(const std::string& primaryId, std::vector<MatchOutcome>& outMatches) {
    auto read = ReadConnection();
    repository::HistoryRepository::GetMatchOutcomes(read.Get(), primaryId, outMatches);
}

void DatabaseManager::GetMatchMmrContext(const std::string& primaryId, std::vector<MatchMmrContext>& out) {
    auto read = ReadConnection();
    repository::HistoryRepository::GetMatchMmrContext(read.Get(), primaryId, out);
}

bool DatabaseManager::AsyncLoadInsights(const std::string& primaryId) {
    if (!m_state) return false;
    std::string pid = primaryId;
    const auto requestId = m_state->insights.RequestInsights(pid);
    return m_jobQueue.Enqueue([this, pid, requestId]() {
        std::vector<PersonRecord> people;
        std::vector<MatchOutcome> outcomes;
        std::vector<MatchMmrContext> mmrContext;
        std::vector<SessionRecap> sessions;
        std::vector<AnalyticsMatchRow> analyticsMatches;
        PrepareSessionsForRead(pid);
        {
            auto read = ReadConnection();
            auto& db = read.Get();
            repository::HistoryRepository::GetPeopleRecords(db, pid, people);
            repository::HistoryRepository::GetMatchOutcomes(db, pid, outcomes);
            repository::HistoryRepository::GetMatchMmrContext(db, pid, mmrContext);
            sessions = repository::SessionRepository::ListSessions(db, pid, 0, 200);
            analyticsMatches = repository::HistoryRepository::GetAnalyticsMatches(db, pid, 300);
        }
        m_state->insights.PublishInsights(
            requestId, pid, std::move(people), std::move(outcomes), std::move(mmrContext), std::move(sessions), std::move(analyticsMatches));
    },
                              DbJobPriority::Coalescable, "insights:" + std::to_string(requestId));
}

void DatabaseManager::GetGamemodeStats(const std::string& primaryId, const std::string& gamemode, int& wins, int& losses, int& gamesPlayed) {
    auto read = ReadConnection();
    repository::HistoryRepository::GetGamemodeStats(read.Get(), primaryId, gamemode, wins, losses, gamesPlayed);
}

void DatabaseManager::GetStreakStats(const std::string& primaryId, int& outCurWin, int& outCurLoss, int& outLongestWin, int& outLongestLoss) {
    auto read = ReadConnection();
    repository::HistoryRepository::GetStreakStats(read.Get(), primaryId, outCurWin, outCurLoss, outLongestWin, outLongestLoss);
}

void DatabaseManager::InvalidateHistoryStats() {
    m_accountStats.InvalidateAll();
    m_detailedStatsSummary.InvalidateAll();
    m_tournamentBracket.InvalidateAll();
    m_seasonSummaries.InvalidateAll();
}

bool DatabaseManager::ExportLocalData(std::string& exportPath, std::string& error) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) {
        error = "Database is not open.";
        return false;
    }
    return repository::TransferService::ExportLocalData(m_db, exportPath, error);
}

bool DatabaseManager::DeleteLocalMatchHistory(std::string& error) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) {
        error = "Database is not open.";
        return false;
    }
    bool ok = repository::TransferService::DeleteLocalMatchHistory(m_db, error);
    if (ok) {
        m_sessionIdByGeneration.clear();
        m_backfillPending.store(false, std::memory_order_release);
        InvalidateHistoryStats();
    }
    return ok;
}

DbMergeResult DatabaseManager::MergeDatabase(const std::string& sourceDbPath) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) {
        return DbMergeResult{.success = false, .error = "Database is not open."};
    }
    auto result = repository::TransferService::MergeDatabase(m_db, sourceDbPath, m_dbPath);
    if (result.matchesCommitted) InvalidateHistoryStats();
    return result;
}

int DatabaseManager::CountDejaVuOffer(const std::filesystem::path& playerCounterPath) {
    std::error_code ec;
    if (playerCounterPath.empty() || !std::filesystem::is_regular_file(playerCounterPath, ec)) return 0;
    {
        auto read = ReadConnection();
        if (!read.Get().IsOpen() || repository::DejaVuImporter::Answered(read.Get())) return 0;
    }
    std::string error;
    const auto rows = repository::DejaVuImporter::LoadFile(playerCounterPath, error);
    if (!rows) {
        std::cerr << "[Database] Ignoring DejaVu history: " << error << "\n";
        return 0;
    }
    return repository::DejaVuImporter::CountPlayers(*rows);
}

void DatabaseManager::AsyncOfferDejaVuImport(std::filesystem::path playerCounterPath, std::vector<std::string> localAccounts) {
    if (!m_state) return;
    (void)m_jobQueue.Enqueue([this, path = std::move(playerCounterPath), ids = std::move(localAccounts)]() {
        const int players = CountDejaVuOffer(path);
        if (players <= 0 || !m_state) return;
        std::vector<std::pair<std::string, std::string>> accounts;
        for (const auto& id : ids) {
            if (id.empty() || id.rfind("Unknown|", 0) == 0) continue;
            if (std::any_of(accounts.begin(), accounts.end(), [&](const auto& account) { return account.first == id; })) continue;
            if (auto name = FindLatestPlayerName(id)) accounts.emplace_back(id, std::move(*name));
        }
        std::lock_guard lock(m_state->ui.dejaVuMutex);
        m_state->ui.dejaVuPath = path.string();
        m_state->ui.dejaVuAccounts = std::move(accounts);
        m_state->ui.dejaVuPlayers.store(players);
    });
}

DejaVuImportResult DatabaseManager::ImportDejaVuHistory(const std::filesystem::path& playerCounterPath, const std::string& account) {
    DejaVuImportResult result;
    const auto rows = repository::DejaVuImporter::LoadFile(playerCounterPath, result.error);
    if (!rows) return result;

    auto lock = LockWriter();
    if (repository::DejaVuImporter::Answered(m_db)) {
        result.error = "DejaVu history was already imported or declined.";
        return result;
    }
    if (!repository::DejaVuImporter::Import(m_db, account, *rows, result.error)) return result;
    result.imported = true;
    result.players = repository::DejaVuImporter::CountPlayers(*rows);
    return result;
}

bool DatabaseManager::DeclineDejaVuImport(std::string& error) {
    auto lock = LockWriter();
    return repository::DejaVuImporter::Decline(m_db, error);
}

void DatabaseManager::AsyncDeclineDejaVuImport() {
    if (!m_jobQueue.Enqueue([this]() {
            std::string error;
            if (!DeclineDejaVuImport(error)) std::cerr << "[Database] Failed to save DejaVu answer: " << error << "\n";
        },
                            DbJobPriority::Critical)) {
        std::cerr << "[Database] Failed to enqueue DejaVu answer.\n";
    }
}

std::vector<PlayerStatRow> DatabaseManager::GetPlayerStatSeries(const std::string& primaryId,
                                                                const std::string& playlistFilter,
                                                                int limit) {
    auto read = ReadConnection();
    return repository::HistoryRepository::GetPlayerStatSeries(read.Get(), primaryId, playlistFilter, limit);
}

std::vector<AnalyticsMatchRow> DatabaseManager::GetAnalyticsMatches(const std::string& primaryId, int limit) {
    auto read = ReadConnection();
    return repository::HistoryRepository::GetAnalyticsMatches(read.Get(), primaryId, limit);
}

DetailedStatsSummary DatabaseManager::GetDetailedStatsSummary() {
    auto read = ReadConnection();
    return repository::HistoryRepository::GetDetailedStatsSummary(read.Get());
}

int DatabaseManager::GetSchemaVersion() {
    auto read = ReadConnection();
    return repository::HistoryRepository::GetSchemaVersion(read.Get());
}

void DatabaseManager::QueryMatches(const MatchQuery& query, std::vector<MatchRow>& outRows, int& outTotalCount) {
    auto read = ReadConnection();
    repository::HistoryRepository::QueryMatches(read.Get(), query, outRows, outTotalCount);
}

void DatabaseManager::AsyncQueryMatches(MatchQuery query, uint64_t requestId, bool append) {
    if (m_state) {
        m_state->historyView.RequestQuery(requestId);
    }

    if (!m_jobQueue.Enqueue([this, q = std::move(query), requestId, append]() {
            std::vector<MatchRow> rows;
            int total = 0;
            QueryMatches(q, rows, total);
            if (m_state) {
                m_state->historyView.PublishQueryResult(requestId, std::move(rows), total, append);
            }
        },
                            DbJobPriority::Normal) &&
        m_state) {
        m_state->historyView.RejectQuery(requestId, append);
    }
}

bool DatabaseManager::GetMatchDetail(int64_t matchId, MatchDetail& outDetail, const std::string& accountPrimaryId) {
    const auto liveAccount = LiveAccount();
    auto read = ReadConnection();
    return repository::HistoryRepository::GetMatchDetail(read.Get(), matchId, outDetail, accountPrimaryId, liveAccount);
}

bool DatabaseManager::GetMatchDetailByGuid(const std::string& matchGuid, MatchDetail& outDetail, const std::string& accountPrimaryId) {
    const auto liveAccount = LiveAccount();
    auto read = ReadConnection();
    return repository::HistoryRepository::GetMatchDetailByGuid(read.Get(), matchGuid, outDetail, accountPrimaryId, liveAccount);
}

void DatabaseManager::QueueMatchDetail(uint64_t requestId, std::function<bool(MatchDetail&)> query) {
    if (m_state && requestId != 0) {
        m_state->historyView.RequestDetail(requestId);
    }
    if (!m_jobQueue.Enqueue([this, requestId, query = std::move(query)]() {
            MatchDetail detail;
            const bool ok = query(detail);
            if (m_state) {
                m_state->historyView.PublishDetailResult(requestId, (ok && detail.found) ? std::optional{std::move(detail)} : std::nullopt);
            }
        },
                            DbJobPriority::Normal) &&
        m_state) {
        m_state->historyView.RejectDetail(requestId);
    }
}

void DatabaseManager::AsyncGetMatchDetail(int64_t matchId, uint64_t requestId, std::string accountPrimaryId) {
    QueueMatchDetail(requestId, [this, matchId, account = std::move(accountPrimaryId)](MatchDetail& detail) {
        return GetMatchDetail(matchId, detail, account);
    });
}

void DatabaseManager::AsyncGetMatchDetailByGuid(std::string matchGuid, uint64_t requestId, std::string accountPrimaryId) {
    QueueMatchDetail(requestId, [this, guid = std::move(matchGuid), account = std::move(accountPrimaryId)](MatchDetail& detail) {
        return GetMatchDetailByGuid(guid, detail, account);
    });
}

bool DatabaseManager::RecordDiscoveredReplay(const std::string& filePath, const std::string& fileName, const std::string& matchGuid,
                                             const std::string& initialState, const std::string& error) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) return false;
    return repository::ReplayRepository::RecordDiscoveredReplay(m_db, filePath, fileName, matchGuid, initialState, error);
}

bool DatabaseManager::UpdateReplayUploadState(int64_t id, const std::string& state, int attempts, int64_t nextAttemptAt, int lastHttpStatus,
                                              const std::string& lastError, const std::string& ballchasingId, const std::string& ballchasingUrl) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) return false;
    return repository::ReplayRepository::UpdateReplayUploadState(m_db, id, state, attempts, nextAttemptAt, lastHttpStatus, lastError, ballchasingId, ballchasingUrl);
}

bool DatabaseManager::SetReplayUploading(int64_t id) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) return false;
    return repository::ReplayRepository::SetReplayUploading(m_db, id);
}

bool DatabaseManager::RecoverStuckUploadingReplays() {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) return false;
    return repository::ReplayRepository::RecoverStuckUploadingReplays(m_db);
}

std::vector<ReplayUploadRecord> DatabaseManager::GetPendingReplayUploads(int limit) {
    auto read = ReadConnection();
    return repository::ReplayRepository::GetPendingReplayUploads(read.Get(), limit);
}

std::optional<ReplayUploadRecord> DatabaseManager::GetReplayUploadByPath(const std::string& filePath) {
    auto read = ReadConnection();
    return repository::ReplayRepository::GetReplayUploadByPath(read.Get(), filePath);
}

ReplayUploadStatus DatabaseManager::GetReplayUploadStatus() {
    auto read = ReadConnection();
    return repository::ReplayRepository::GetReplayUploadStatus(read.Get());
}

void DatabaseManager::AsyncRetryFailedReplayUploads() {
    if (!m_jobQueue.Enqueue([this] {
            auto lock = LockWriter();
            if (!repository::ReplayRepository::RetryFailedReplayUploads(m_db))
                std::cerr << "[Database] Failed to retry replay uploads.\n";
        },
                            DbJobPriority::Critical)) {
        std::cerr << "[Database] Failed to enqueue replay upload retry.\n";
    }
}

bool DatabaseManager::QueryMatchReplayInfo(const std::string& matchGuid, bool& outFound, bool& outRanked, bool& outWin, bool& outResultPending, int& outPlaylistId) {
    auto read = ReadConnection();
    return repository::ReplayRepository::QueryMatchReplayInfo(read.Get(), matchGuid, outFound, outRanked, outWin, outResultPending, outPlaylistId);
}

TrackedAccountInsertResult DatabaseManager::RegisterTrackedAccount(const TrackedAccounts::AccountRecord& record) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) return TrackedAccountInsertResult::Failed;
    const auto result = repository::TrackedAccountsRepository::RegisterTrackedAccount(m_db, record);
    if (result == TrackedAccountInsertResult::Inserted && std::ranges::any_of(record.ranks, [](const auto& entry) {
            const auto& [key, rank] = entry;
            return rank.fetchedAtUnix > 0 && IsRankedObservation(rank, rank.playlistKey.empty() ? key : rank.playlistKey);
        }))
        m_seasonSummaries.Invalidate(record.primaryId);
    return result;
}

std::vector<TrackedAccounts::AccountRecord> DatabaseManager::ListTrackedAccounts() {
    auto read = ReadConnection();
    return repository::TrackedAccountsRepository::ListTrackedAccounts(read.Get());
}

std::optional<TrackedAccounts::AccountRecord> DatabaseManager::GetTrackedAccount(const std::string& primaryId) {
    auto read = ReadConnection();
    return repository::TrackedAccountsRepository::GetTrackedAccount(read.Get(), primaryId);
}

bool DatabaseManager::UpdateTrackedAccountNickname(const std::string& primaryId, const std::string& nickname) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) return false;
    return repository::TrackedAccountsRepository::UpdateTrackedAccountNickname(m_db, primaryId, nickname);
}

bool DatabaseManager::UpdateTrackedAccountLastSeen(const std::string& primaryId, const std::string& lastKnownName, int64_t seenAtUnix) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) return false;
    return repository::TrackedAccountsRepository::UpdateTrackedAccountLastSeen(m_db, primaryId, lastKnownName, seenAtUnix);
}

bool DatabaseManager::UpdateTrackedAccountRefreshAttempt(const std::string& primaryId, int64_t attemptedAtUnix) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) return false;
    return repository::TrackedAccountsRepository::UpdateTrackedAccountRefreshAttempt(m_db, primaryId, attemptedAtUnix);
}

bool DatabaseManager::UpdateTrackedAccountLastKnownName(const std::string& primaryId, const std::string& lastKnownName) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) return false;
    return repository::TrackedAccountsRepository::UpdateTrackedAccountLastKnownName(m_db, primaryId, lastKnownName);
}

std::optional<std::string> DatabaseManager::FindLatestPlayerName(const std::string& primaryId) {
    auto read = ReadConnection();
    return repository::TrackedAccountsRepository::FindLatestPlayerName(read.Get(), primaryId);
}

bool DatabaseManager::SaveTrackedAccountRanks(const std::string& primaryId,
                                              const std::vector<TrackedAccounts::PlaylistRank>& ranks,
                                              int64_t fetchedAtUnix) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) return false;
    const bool saved = repository::TrackedAccountsRepository::SaveTrackedAccountRanks(m_db, primaryId, ranks, fetchedAtUnix);
    if (saved && std::ranges::any_of(ranks, [](const auto& rank) { return IsRankedObservation(rank, rank.playlistKey); }))
        m_seasonSummaries.Invalidate(primaryId);
    return saved;
}

std::map<std::string, TrackedAccounts::PlaylistRank> DatabaseManager::GetTrackedAccountRanks(const std::string& primaryId) {
    auto read = ReadConnection();
    return repository::TrackedAccountsRepository::GetTrackedAccountRanks(read.Get(), primaryId);
}

std::vector<TrackedAccounts::RankHistorySeries> DatabaseManager::GetTrackedAccountRankHistory(
    const std::vector<std::string>& primaryIds, const std::string& playlistKey, int64_t sinceUnix) {
    auto read = ReadConnection();
    return repository::TrackedAccountsRepository::GetTrackedAccountRankHistory(read.Get(), primaryIds, playlistKey, sinceUnix);
}

bool DatabaseManager::DeleteTrackedAccount(const std::string& primaryId) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) return false;
    const bool deleted = repository::TrackedAccountsRepository::DeleteTrackedAccount(m_db, primaryId);
    if (deleted) m_seasonSummaries.Invalidate(primaryId);
    return deleted;
}

int DatabaseManager::ImportTrackedAccounts(const std::vector<TrackedAccounts::AccountRecord>& records) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) return 0;
    return repository::TrackedAccountsRepository::ImportTrackedAccounts(m_db, records);
}

std::optional<std::vector<PlayerNotes::Note>> DatabaseManager::ListPlayerNotes() {
    auto read = ReadConnection();
    return repository::PlayerNotesRepository::ListPlayerNotes(read.Get());
}

std::optional<std::vector<PlayerNotes::Tag>> DatabaseManager::ListPlayerTags() {
    auto read = ReadConnection();
    return repository::PlayerNotesRepository::ListPlayerTags(read.Get());
}

std::optional<std::vector<std::string>> DatabaseManager::GetPlayerTags(const PlayerNotes::Identity& identity) {
    auto read = ReadConnection();
    return repository::PlayerNotesRepository::GetPlayerTags(read.Get(), identity);
}

bool DatabaseManager::SetPlayerTag(const PlayerNotes::Identity& identity, std::string_view tag, bool add,
                                   int64_t nowUnix, std::string* error) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) {
        if (error) *error = "The local database is unavailable.";
        return false;
    }
    return repository::PlayerNotesRepository::SetPlayerTag(m_db, identity, tag, add, nowUnix, error);
}

void DatabaseManager::AsyncSetPlayerTag(PlayerNotes::Identity identity, std::string tag, bool add, uint64_t requestId) {
    (void)m_jobQueue.Enqueue([this, id = std::move(identity), t = std::move(tag), add, requestId]() {
        const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count();
        std::string error;
        const bool ok = SetPlayerTag(id, t, add, now, &error);
        auto tags = ok ? GetPlayerTags(id) : std::nullopt;
        if (m_state) {
            m_state->notes.PublishTagUpdated(requestId, ok, error, id, std::move(tags));
        }
    },
                             DbJobPriority::Critical);
}

std::optional<PlayerScoutProfile> DatabaseManager::GetPlayerScoutProfile(const std::string& account, const std::string& playerId) {
    auto read = ReadConnection();
    return repository::PlayerNotesRepository::GetPlayerScoutProfile(read.Get(), account, playerId);
}

void DatabaseManager::AsyncGetPlayerScout(std::string account, std::string playerId, uint64_t requestId) {
    (void)m_jobQueue.Enqueue([this, acct = std::move(account), pid = std::move(playerId), requestId]() {
        auto profile = GetPlayerScoutProfile(acct, pid);
        if (m_state) {
            m_state->scout.PublishScout(requestId, pid, profile.has_value(), std::move(profile));
        }
    },
                             DbJobPriority::Normal);
}

std::optional<PlayerNotes::Note> DatabaseManager::GetPlayerNote(const PlayerNotes::Identity& identity) {
    auto read = ReadConnection();
    return repository::PlayerNotesRepository::GetPlayerNote(read.Get(), identity);
}

bool DatabaseManager::SavePlayerNote(const PlayerNotes::Identity& identity, std::string_view text, std::string_view lastKnownName,
                                     int64_t nowUnix, std::string* error) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) {
        if (error) *error = "The local database is unavailable.";
        return false;
    }
    return repository::PlayerNotesRepository::SavePlayerNote(m_db, identity, text, lastKnownName, nowUnix, error);
}

bool DatabaseManager::DeletePlayerNote(const PlayerNotes::Identity& identity, std::string* error) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) {
        if (error) *error = "The local database is unavailable.";
        return false;
    }
    return repository::PlayerNotesRepository::DeletePlayerNote(m_db, identity, error);
}

void DatabaseManager::AsyncLoadPlayerNotes() {
    (void)m_jobQueue.Enqueue([this]() {
        auto notes = ListPlayerNotes();
        auto tags = ListPlayerTags();
        if (!m_state) return;

        std::unordered_map<std::string, PlayerNotes::Note> notesMap;
        std::unordered_map<std::string, std::vector<std::string>> tagsMap;
        if (notes.has_value()) {
            for (auto& n : *notes)
                notesMap.emplace(n.identity.Key(), std::move(n));
        }
        if (tags.has_value()) {
            for (auto& t : *tags)
                tagsMap[t.identity.Key()].push_back(std::move(t.text));
        }

        m_state->notes.PublishLoaded(!notes.has_value(), std::move(notesMap), std::move(tagsMap));
    },
                             DbJobPriority::Normal);
}

void DatabaseManager::AsyncSavePlayerNote(PlayerNotes::Identity identity, std::string text, std::string lastKnownName, uint64_t requestId) {
    (void)m_jobQueue.Enqueue([this, id = std::move(identity), text = std::move(text), name = std::move(lastKnownName), requestId]() {
        const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count();
        std::string error;
        const bool ok = PlayerNotes::NormalizeNote(text).empty()
                            ? DeletePlayerNote(id, &error)
                            : SavePlayerNote(id, text, name, now, &error);
        if (m_state) {
            m_state->notes.PublishNoteSaved(requestId, ok, error, id, text, name, now);
        }
    },
                             DbJobPriority::Critical);
}

void DatabaseManager::AsyncDeletePlayerNote(PlayerNotes::Identity identity, uint64_t requestId) {
    (void)m_jobQueue.Enqueue([this, id = std::move(identity), requestId]() {
        std::string error;
        const bool ok = DeletePlayerNote(id, &error);
        if (m_state) {
            m_state->notes.PublishNoteDeleted(requestId, ok, error, id);
        }
    },
                             DbJobPriority::Critical);
}

// Settings
bool DatabaseManager::SetSetting(const std::string& key, const std::string& value) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) return false;

    try {
        const char* sql = "INSERT OR REPLACE INTO Settings (key, value) VALUES (?, ?);";
        database::sqlite::Statement stmt(m_db, sql);
        stmt.Bind(1, key);
        stmt.Bind(2, value);
        stmt.Execute();
        return true;
    } catch (...) {
        return false;
    }
}

void DatabaseManager::AsyncSetSetting(std::string key, std::string value) {
    if (!m_jobQueue.Enqueue([this, k = std::move(key), v = std::move(value)]() {
            (void)SetSetting(k, v);
        },
                            DbJobPriority::Critical)) {
        std::cerr << "[Database] Failed to enqueue setting write for " << key << ".\n";
    }
}

std::string DatabaseManager::GetSetting(const std::string& key, const std::string& defaultValue) {
    auto read = ReadConnection();
    if (!read.Get().IsOpen()) return defaultValue;
    try {
        database::sqlite::Statement stmt(read.Get(), "SELECT value FROM Settings WHERE key = ?;");
        stmt.Bind(1, key);
        if (stmt.Step() && !stmt.IsNull(0)) {
            return stmt.Get<std::string>(0);
        }
    } catch (...) {
    }
    return defaultValue;
}

bool DatabaseManager::UpsertSeasons(const std::vector<SeasonRecord>& seasons) {
    auto lock = LockWriter();
    const bool saved = repository::SeasonRepository::UpsertSeasons(m_db, seasons);
    if (saved && !seasons.empty()) m_seasonSummaries.InvalidateAll();
    return saved;
}

std::vector<SeasonRecord> DatabaseManager::GetSeasons() {
    auto read = ReadConnection();
    return repository::SeasonRepository::GetSeasons(read.Get());
}

bool DatabaseManager::ObserveRankedSeason(const std::string& primaryId, const std::string& playlistKey,
                                          int matchesPlayed, int64_t observedAt) {
    auto lock = LockWriter();
    using Outcome = repository::SeasonRepository::ObserveOutcome;
    const auto outcome = repository::SeasonRepository::ObserveRankedSeason(m_db, primaryId, playlistKey, matchesPlayed, observedAt);
    if (outcome == Outcome::SeasonInserted) m_seasonSummaries.InvalidateAll();
    return outcome != Outcome::Failed;
}

bool DatabaseManager::SaveTrackedAccountRewards(const std::string& primaryId, int season, int level, int wins, int64_t observedAt) {
    auto lock = LockWriter();
    return repository::SeasonRepository::SaveTrackedAccountRewards(m_db, primaryId, season, level, wins, observedAt);
}

std::optional<TrackedAccountReward> DatabaseManager::GetTrackedAccountRewards(const std::string& primaryId, int season) {
    auto read = ReadConnection();
    return repository::SeasonRepository::GetTrackedAccountRewards(read.Get(), primaryId, season);
}
