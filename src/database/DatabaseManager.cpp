#include "DatabaseManager.hpp"
#include "DatabaseDetail.hpp"
#include "database/AutoBackup.hpp"
#include "database/repository/HistoryRepository.hpp"
#include "database/repository/MatchRepository.hpp"
#include "database/repository/MatchRatingAttributions.hpp"
#include "database/repository/Migrations.hpp"
#include "database/repository/DejaVuImporter.hpp"
#include "database/repository/PlayerNotesRepository.hpp"
#include "database/repository/RankHistoryRecovery.hpp"
#include "database/repository/ReplayRepository.hpp"
#include "database/repository/SeasonRepository.hpp"
#include "database/repository/SessionRepository.hpp"
#include "database/repository/TrackedAccountsRepository.hpp"
#include "database/repository/TransferService.hpp"
#include "database/sqlite/Statement.hpp"
#include "database/sqlite/Transaction.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include <nlohmann/json.hpp>
#include "network/telemetry/TelemetryManager.hpp"
#include "network/telemetry/SummaryService.hpp"

#include <algorithm>
#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>
#include <utility>

namespace repository = database::repository;
namespace sqlite = database::sqlite;

namespace {
    bool IsRankedObservation(const TrackedAccounts::PlaylistRank& rank, std::string_view playlist) {
        return rank.mmr && *rank.mmr > 0 && playlist != "casual" && playlist != "t" &&
               TrackedAccounts::IsSupportedPlaylistKey(playlist);
    }
    struct MatchPageAccount {
        std::string_view account;

        friend bool operator==(const MatchPageKey& key, MatchPageAccount lookup) {
            return key.query.account == lookup.account;
        }
    };
}

DatabaseManager::DatabaseManager()
    : m_accountStats(m_jobQueue, "account_stats", [this](const AccountStatsKey& key) {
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
      }),
      m_insights(m_jobQueue, "insights", [this](const InsightsKey& key) {
          InsightsHistory result;
          if (key.account.empty()) return result;
          auto read = ReadConnection();
          auto& db = read.Get();
          auto people = repository::HistoryRepository::QueryEncounterRecords(db, key.account);
          if (!people) throw std::runtime_error("Could not load Insights encounters");
          result.people = std::move(*people);
          repository::HistoryRepository::GetMatchOutcomes(db, key.account, result.outcomes);
          repository::HistoryRepository::GetMatchMmrContext(db, key.account, result.mmrContext);
          result.sessions = repository::SessionRepository::ListSessions(db, key.account, 0, 200);
          result.analyticsMatches = repository::HistoryRepository::GetAnalyticsMatches(db, key.account, 300);
          return result;
      }),
      m_recapMatches(m_jobQueue, "recap_matches", [this](const RecapMatchesKey& key) {
          if (key.account.empty() || (key.sessionId <= 0 && key.matchGuids.empty())) return std::vector<MatchRow>{};
          auto read = ReadConnection();
          return repository::HistoryRepository::GetRecapMatches(read.Get(), key);
      }),
      m_matchPage(m_jobQueue, "match_page", [this](const MatchPageKey& key) {
          MatchPage page;
          QueryMatches(key.query, page.rows, page.total);
          return page;
      }),
      m_matchDetail(m_jobQueue, "match_detail", [this](const MatchDetailKey& key) {
          MatchDetail detail;
          if (const auto* id = std::get_if<int64_t>(&key.match))
              GetMatchDetail(*id, detail, key.account);
          else
              GetMatchDetailByGuid(std::get<std::string>(key.match), detail, key.account);
          return detail;
      }),
      m_recentMatches(m_jobQueue, "recent_matches", [this](const RecentMatchesKey& key) {
          if (key.account.empty()) return std::vector<SessionMatchSummary>{};
          auto read = ReadConnection();
          return repository::HistoryRepository::GetRecentMatchHistory(read.Get(), key.account, key.limit);
      }),
      m_streamingRecentMatches(m_jobQueue, "streaming_recent_matches", [this](const RecentMatchesKey& key) {
          if (key.account.empty()) return std::vector<SessionMatchSummary>{};
          auto read = ReadConnection();
          return repository::HistoryRepository::GetRecentMatchHistory(read.Get(), key.account, key.limit, true);
      }),
      m_lifetimeMmr(m_jobQueue, "lifetime_mmr", [this](const LifetimeMmrKey& key) {
          if (key.account.empty()) return LifetimeMmrSeries{};
          auto read = ReadConnection();
          return repository::HistoryRepository::GetLifetimeMmrHistory(read.Get(), key.account, key.playlist);
      }),
      m_playerScout(m_jobQueue, "player_scout", [this](const PlayerScoutKey& key) {
          auto profile = GetPlayerScoutProfile(key.account, key.playerId);
          if (!profile && !key.account.empty() && !key.playerId.empty() && key.account != key.playerId)
              throw std::runtime_error("Could not load player scout profile");
          return profile;
      }) {}

DatabaseManager::~DatabaseManager() {
    m_jobQueue.StopAndDrain();

    m_readerPool.Shutdown();

    auto lock = LockWriter();
    m_db.Close();
}

bool DatabaseManager::Initialize(const std::string& dbPath, std::string preferredAccount) {
    auto lock = LockWriter();
    m_dbPath = dbPath;
    m_initializationError.clear();
    m_requiresNewerVersion = false;

    try {
        m_db = database::sqlite::Connection::Open(dbPath);
        repository::RegisterMatchRatingDelta(m_db);
    } catch (const std::exception& e) {
        m_initializationError = std::string("The database file could not be opened: ") + e.what();
        std::cerr << "[Database] Failed to open SQLite database: " << e.what() << "\n";
        return false;
    }

    m_db.BusyTimeout(5000);

    int version;
    try {
        database::sqlite::Statement probe(m_db, "SELECT COUNT(*) FROM sqlite_master;");
        (void)probe.Step();
        version = m_db.UserVersion();
    } catch (const std::exception& e) {
        m_initializationError = "The database file is damaged or is not an OmniStats database.";
        std::cerr << "[Database] Database file is unreadable: " << e.what() << "\n";
        m_db.Close();
        return false;
    }

    if (version > repository::Migrations::LatestVersion()) {
        m_requiresNewerVersion = true;
        m_initializationError = "This database uses schema version " + std::to_string(version) +
                                ", which is newer than this version of OmniStats supports. Update OmniStats to open it.";
        m_db.Close();
        return false;
    }
    if (!repository::Migrations::BackupBeforeUpgrade(m_db, version, m_initializationError)) {
        m_db.Close();
        return false;
    }

    std::string foreignKeyFailure;
    if (repository::Migrations::RepairForeignKeyViolations(m_db, foreignKeyFailure)) {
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

    if (!repository::Migrations::Migrate(m_db, version, m_initializationError)) {
        if (m_initializationError.empty()) m_initializationError = "Required OmniStats database tables are missing.";
        std::cerr << "[Database] " << m_initializationError << "\n";
        m_db.Close();
        return false;
    }
    repository::Migrations::RepairArenaNames(m_db);
    try {
        // Older installs stored only a flag, not a navigable match ID
        sqlite::Statement recorded(m_db, R"(
            SELECT CASE WHEN value LIKE 'id:%' THEN CAST(substr(value, 4) AS INTEGER) ELSE -1 END
            FROM Settings WHERE key = 'local_match_recorded';
        )");
        m_firstRecordedMatchId.store(recorded.Step() ? recorded.Get<int64_t>(0) : 0, std::memory_order_relaxed);
    } catch (const sqlite::SqliteError& e) {
        std::cerr << "[Database] Failed to read first match status: " << e.what() << "\n";
    }

    if (!DatabaseDetail::IsInMemoryDbPath(dbPath)) {
        try {
            m_unsavedMatches = database::PendingMatchWrite::Restore(m_db);
        } catch (const std::exception& e) {
            std::cerr << "[Database] Could not open saved match writes: " << e.what() << "\n";
            m_initializationError = "Could not read the matches waiting to be saved.";
            m_db.Close();
            return false;
        }
        if (!m_unsavedMatches.empty()) {
            lock.unlock();
            RetryUnsavedMatches();
            lock.lock();
        }
    }
    if (repository::SessionRepository::HasUnlinkedMatches(m_db) ||
        repository::SessionRepository::HasUnversionedBackfills(m_db)) {
        (void)m_jobQueue.Enqueue([this, account = std::move(preferredAccount)] {
            BackfillSessions({.preferredAccount = account});
        },
                                 DbJobPriority::Critical);
    }

    if (!DatabaseDetail::IsInMemoryDbPath(dbPath)) {
        m_readerPool.Initialize(dbPath, 3);
    }

    return true;
}

void DatabaseManager::SetTelemetryManager(std::shared_ptr<TelemetryManager> tm) {
    auto lock = LockWriter();
    m_telemetry.store(tm);
    if (!tm) return;
    auto recovered = std::move(m_recoveredMatches);
    const bool confirmed = std::exchange(m_recoveredFirstResult, false);
    lock.unlock();
    for (auto& attribution : recovered)
        tm->RecordMatchTracked(std::move(attribution));
    if (confirmed) tm->RecordMilestone(TelemetryManager::Milestone::FirstMatchConfirmed);
}

TelemetryManager::MatchAttribution DatabaseManager::CaptureMatchAttribution() const {
    const auto telemetry = m_telemetry.load();
    return telemetry ? telemetry->CaptureMatchAttribution() : TelemetryManager::MatchAttribution{};
}

void DatabaseManager::MarkRecordedMatchOnWriter(int64_t matchId) {
    if (HasRecordedMatch()) return;
    m_firstRecordedMatchId.store(matchId, std::memory_order_relaxed);
    if (const auto telemetry = m_telemetry.load())
        telemetry->RecordMilestone(TelemetryManager::Milestone::FirstMatchConfirmed);
    else
        m_recoveredFirstResult = true;
}

bool DatabaseManager::SaveMatch(const MatchSaveSnapshot& snapshot, const std::optional<SessionBackfillContext>& backfill) {
    auto attribution = CaptureMatchAttribution();
    WriteStatus status;
    return SaveMatchOnWriter(snapshot, backfill, attribution, status) != SaveOutcome::Failed;
}

DatabaseManager::SaveOutcome DatabaseManager::SaveMatchOnWriter(const MatchSaveSnapshot& snapshot,
                                                                const std::optional<SessionBackfillContext>& backfill,
                                                                TelemetryManager::MatchAttribution& attribution, WriteStatus& status) {
    std::shared_ptr<TelemetryManager> telemetry;
    bool needsBackfill = false;
    using Outcome = repository::MatchRepository::SaveOutcome;
    Outcome outcome;
    {
        auto lock = LockWriter();
        status.firstResult = !HasRecordedMatch();
        outcome = repository::MatchRepository::SaveMatch(m_db, snapshot, &status);
        if (outcome == Outcome::Inserted) {
            telemetry = m_telemetry.load();
            if (!telemetry && status.journaled) m_recoveredMatches.push_back(std::move(attribution));
            // A replay can arrive as soon as the writer unlocks
            if (!snapshot.resultPending && m_summaries) m_summaries->OnMatchSaved(snapshot);
            const auto* playlist = PlaylistMetadata::Find(snapshot.playlistId);
            const bool affectsSeason = !PlaylistMetadata::HasAuthoritativeId(snapshot.playlistId) ||
                                       (playlist && playlist->playlistClass == PlaylistMetadata::PlaylistClass::Ranked);
            for (const auto& [id, player] : snapshot.roster) {
                if (player.primaryId.empty()) continue;
                m_matchPage.Invalidate(MatchPageAccount{player.primaryId});
                m_recentMatches.Invalidate(player.primaryId);
                m_streamingRecentMatches.Invalidate(player.primaryId);
                m_lifetimeMmr.Invalidate(player.primaryId);
                m_recapMatches.Invalidate(player.primaryId);
                if (!snapshot.resultPending) {
                    m_accountStats.Invalidate(player.primaryId);
                    m_insights.Invalidate(player.primaryId);
                    if (affectsSeason) m_seasonSummaries.Invalidate(player.primaryId);
                }
            }
        } else if (outcome == Outcome::Confirmed) {
            // The pending row can have a different roster
            m_accountStats.InvalidateAll();
            m_insights.InvalidateAll();
        }
        const bool recorded = outcome != Outcome::Failed && status.confirmedMatchId != 0;
        if (recorded) MarkRecordedMatchOnWriter(status.confirmedMatchId);
        needsBackfill = backfill && recorded;
        if (outcome == Outcome::Confirmed || outcome == Outcome::Removed) {
            m_matchPage.InvalidateAll();
            m_recapMatches.InvalidateAll();
            m_seasonSummaries.InvalidateAll();
            m_recentMatches.InvalidateAll();
            m_streamingRecentMatches.InvalidateAll();
            m_lifetimeMmr.InvalidateAll();
        }
        if (outcome == Outcome::Inserted || outcome == Outcome::Confirmed || outcome == Outcome::Removed) {
            m_detailedStatsSummary.InvalidateAll();
            m_tournamentBracket.InvalidateAll();
        }
        if (outcome == Outcome::Inserted || outcome == Outcome::Confirmed || outcome == Outcome::Removed)
            m_matchDetail.InvalidateAll();
    }
    // Later writes can contain matches outside the captured GUIDs
    if (needsBackfill) BackfillSessions(*backfill);
    if (telemetry) {
        try {
            telemetry->RecordMatchTracked(std::move(attribution));
        } catch (const std::exception& e) {
            std::cerr << "[Database] Failed to record tracked match telemetry: " << e.what() << "\n";
        }
    }
    return outcome;
}

void DatabaseManager::AcceptHistoryEffects(const database::HistoryOverlayInput& input) {
    m_historyOverlay.Accept(input);
}

database::ReadSnapshot<std::vector<SessionMatchSummary>> DatabaseManager::RecentHistory(RecentMatchesKey::View key) {
    const auto saved = m_recentMatches.Use(RecentMatchesKey::View{key.account, key.limit + kPreviousGamesMaxLimit});
    return m_historyOverlay.Recent(key, saved);
}

database::ReadSnapshot<LifetimeMmrSeries> DatabaseManager::LifetimeHistory(LifetimeMmrKey::View key) {
    const auto saved = m_lifetimeMmr.Use(key);
    return m_historyOverlay.Lifetime(key, saved);
}

void DatabaseManager::AsyncSaveMatch(MatchSaveSnapshot snapshot, std::optional<SessionBackfillContext> backfill) {
    if (!m_jobQueue.Enqueue([this, snap = std::move(snapshot), context = std::move(backfill),
                             attribution = CaptureMatchAttribution()]() mutable {
            WriteStatus status;
            if (m_unsavedMatches.empty() && SaveMatchOnWriter(snap, context, attribution, status) != SaveOutcome::Failed) return;
            DeferMatchWrite({database::PendingMatchWrite::Capture{std::move(snap), std::move(context), std::move(attribution)}});
        },
                            DbJobPriority::Critical)) {
        std::cerr << "[Database] Failed to enqueue match save during shutdown.\n";
    }
}

DatabaseManager::MatchWriteResult DatabaseManager::TryMatchWrite(database::PendingMatchWrite& write) {
    using Write = database::PendingMatchWrite;
    WriteStatus status{.journaled = write.journaled};
    if (auto* save = std::get_if<Write::Capture>(&write.data)) {
        const auto result = SaveMatchOnWriter(save->snapshot, save->backfill, save->attribution, status);
        if (result == SaveOutcome::Failed) return MatchWriteResult::Deferred;
        if (result != SaveOutcome::Skipped) return MatchWriteResult::Applied;
    } else if (const auto* span = std::get_if<Write::Ratings>(&write.data)) {
        if (ApplyRatingSpanOnWriter(*span, status)) return MatchWriteResult::Applied;
    } else if (const auto* recap = std::get_if<Write::Recap>(&write.data)) {
        const auto* context = recap->backfill ? &*recap->backfill : nullptr;
        return PersistSession(recap->session, context, recap->update, write.journaled)
                   ? MatchWriteResult::Applied
                   : MatchWriteResult::Deferred;
    } else {
        const auto& decision = std::get<Write::Decision>(write.data);
        if (SetMatchResultOnWriter(decision.matchId, decision.account, decision.won, status)) {
            if (decision.committed) decision.committed();
            return MatchWriteResult::Applied;
        }
    }
    if (status.retry) return MatchWriteResult::Deferred;
    if (write.journaled) {
        // A duplicate or stale decision has no match transaction to consume its journal entry
        auto lock = LockWriter();
        try {
            sqlite::Transaction tx(m_db, sqlite::TransactionType::Immediate);
            Write::Acknowledge(m_db);
            tx.Commit();
        } catch (const sqlite::SqliteError& e) {
            std::cerr << "[Database] Failed to retire a match write: " << e.what() << "\n";
            return MatchWriteResult::Deferred;
        }
    }
    return MatchWriteResult::Ignored;
}

void DatabaseManager::DeferMatchWrite(database::PendingMatchWrite&& write) {
    const bool first = m_unsavedMatches.empty();
    const bool canAppend = first || m_unsavedMatches.back().journaled;
    m_unsavedMatches.push_back(std::move(write));
    m_unsavedMatchCount.store(static_cast<int>(m_unsavedMatches.size()), std::memory_order_relaxed);
    if (canAppend) JournalUnsavedMatches();
    if (first) {
        m_matchRetryDelay = std::chrono::seconds(1);
        m_jobQueue.ScheduleRetry(m_matchRetryDelay, [this] { RetryUnsavedMatches(); });
    }
}

void DatabaseManager::JournalUnsavedMatches() {
    if (DatabaseDetail::IsInMemoryDbPath(m_dbPath) || m_unsavedMatches.back().journaled) return;
    auto lock = LockWriter();
    // A blocked writer has already waited through SQLite's busy timeout
    m_db.BusyTimeout(0);
    for (auto& write : m_unsavedMatches) {
        if (write.journaled) continue;
        write.AppendToJournal(m_db);
        if (!write.journaled) break;
    }
    m_db.BusyTimeout(5000);
}

void DatabaseManager::RetryUnsavedMatches() {
    if (m_unsavedMatches.empty()) return;
    const auto before = m_unsavedMatches.size();
    while (!m_unsavedMatches.empty()) {
        if (TryMatchWrite(m_unsavedMatches.front()) == MatchWriteResult::Deferred) break;
        m_unsavedMatches.pop_front();
    }
    m_unsavedMatchCount.store(static_cast<int>(m_unsavedMatches.size()), std::memory_order_relaxed);
    if (m_unsavedMatches.empty()) {
        m_jobQueue.ScheduleRetry({}, {});
        return;
    }
    JournalUnsavedMatches();
    m_matchRetryDelay = m_unsavedMatches.size() < before ? std::chrono::seconds(1)
                                                         : (std::min)(m_matchRetryDelay * 2, std::chrono::seconds(60));
    m_jobQueue.ScheduleRetry(m_matchRetryDelay, [this] { RetryUnsavedMatches(); });
}

void DatabaseManager::AsyncRetryUnsavedMatches() {
    (void)m_jobQueue.Enqueue([this] { RetryUnsavedMatches(); }, DbJobPriority::Critical);
}

void DatabaseManager::AsyncBackUpIfDue() {
    if (DatabaseDetail::IsInMemoryDbPath(m_dbPath)) return;
    (void)m_jobQueue.Enqueue([path = m_dbPath] {
        try {
            if (database::AutoBackup::RunIfDue(path)) std::cout << "[Database] Saved the weekly backup.\n";
        } catch (const std::exception& e) {
            std::cerr << "[Database] Weekly backup failed: " << e.what() << "\n";
        }
    });
}

bool DatabaseManager::RunOnWriter(const std::function<bool()>& write, std::string& error) {
    database::RenderThreadGuard::Check();
    auto task = std::make_shared<std::packaged_task<bool()>>(write);
    auto result = task->get_future();
    if (!m_jobQueue.Enqueue([task] { (*task)(); }, DbJobPriority::Critical)) {
        error = "The database is shutting down.";
        return false;
    }
    return result.get();
}

bool DatabaseManager::DeleteMatch(int64_t matchId, const std::string& account, std::string& error) {
    return RunOnWriter([&] {
        RetryUnsavedMatches();
        if (!m_unsavedMatches.empty()) {
            error = "Wait for your match history to finish saving, then try again.";
            return false;
        }
        if (!DeleteMatchOnWriter(matchId, account, error)) return false;
        if (FirstRecordedMatchId() == matchId) m_firstRecordedMatchId.store(-1, std::memory_order_relaxed);
        return true;
    },
                       error);
}

bool DatabaseManager::SetMatchResult(int64_t matchId, const std::string& account, bool won, std::string& error,
                                     std::function<void()> committed) {
    return RunOnWriter([&] {
        database::PendingMatchWrite write{database::PendingMatchWrite::Decision{matchId, account, won, std::move(committed)}};
        const auto result = m_unsavedMatches.empty() ? TryMatchWrite(write) : MatchWriteResult::Deferred;
        if (result == MatchWriteResult::Applied) return true;
        if (result == MatchWriteResult::Deferred) DeferMatchWrite(std::move(write));
        error = result == MatchWriteResult::Deferred ? "OmniStats will try again automatically." : "It may already have a result.";
        return false;
    },
                       error);
}

bool DatabaseManager::SetMatchResultOnWriter(int64_t matchId, const std::string& account, bool won, WriteStatus& status) {
    auto lock = LockWriter();
    status.firstResult = !HasRecordedMatch();
    if (!repository::MatchRepository::SetPendingResult(m_db, matchId, account, won, &status)) return false;
    MarkRecordedMatchOnWriter(matchId);
    try {
        database::sqlite::Statement saved(m_db, R"(
            SELECT m.match_guid, p.id, CAST(ROUND(unixepoch(m.timestamp, 'subsec') * 1000) AS INTEGER)
            FROM Matches m JOIN MatchPlayers p ON p.match_id = m.id AND p.primary_id = ?2
            WHERE m.id = ?1 AND m.rating_generation IS NOT NULL;
        )");
        saved.Bind(1, matchId);
        saved.Bind(2, account);
        if (saved.Step()) {
            if (const auto rating = repository::MatchRatingAttributions::Read(m_db, saved.Get<int64_t>(1))) {
                const auto guid = saved.Get<std::string>(0);
                database::HistoryOverlayInput settled;
                settled.ratings.push_back({account, guid, *rating, saved.Get<int64_t>(2), won, won});
                m_historyOverlay.Accept(settled);
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "[Database] Couldn't refresh a settled match: " << e.what() << "\n";
    }
    InvalidateMatchHistory();
    return true;
}

bool DatabaseManager::DeleteMatchOnWriter(int64_t matchId, const std::string& account, std::string& error) {
    auto lock = LockWriter();
    std::string guid;
    int64_t endedAtMs = 0;
    try {
        database::sqlite::Statement match(m_db, "SELECT COALESCE(match_guid, ''), COALESCE(unixepoch(timestamp), 0) * 1000 FROM Matches WHERE id = ?1;");
        match.Bind(1, matchId);
        if (match.Step()) {
            guid = match.Get<std::string>(0);
            endedAtMs = match.Get<int64_t>(1);
        }
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
    if (!repository::MatchRepository::DeleteMatch(m_db, matchId)) {
        error = "The match couldn't be removed from the database.";
        return false;
    }
    database::HistoryOverlayInput removed;
    removed.voided = database::HistoryOverlayInput::Voided{account, guid, endedAtMs};
    m_historyOverlay.Accept(removed);
    InvalidateMatchHistory();
    return true;
}

void DatabaseManager::InvalidateMatchHistory() {
    m_accountStats.InvalidateAll();
    m_detailedStatsSummary.InvalidateAll();
    m_tournamentBracket.InvalidateAll();
    m_seasonSummaries.InvalidateAll();
    m_insights.InvalidateAll();
    m_recapMatches.InvalidateAll();
    m_matchPage.InvalidateAll();
    m_matchDetail.InvalidateAll();
    m_recentMatches.InvalidateAll();
    m_streamingRecentMatches.InvalidateAll();
    m_lifetimeMmr.InvalidateAll();
    m_playerScout.InvalidateAll();
}

void DatabaseManager::AsyncAfterQueuedSaves(std::function<void()> job) {
    (void)m_jobQueue.Enqueue(std::move(job), DbJobPriority::Normal);
}

bool DatabaseManager::ApplyRatingSpan(std::span<const MatchRatingWrite> span) {
    WriteStatus status;
    return ApplyRatingSpanOnWriter(span, status);
}

bool DatabaseManager::ApplyRatingSpanOnWriter(std::span<const MatchRatingWrite> span, WriteStatus& status) {
    auto lock = LockWriter();
    status.firstResult = !HasRecordedMatch();
    if (!m_db.IsOpen() || !repository::MatchRepository::ApplyRatingSpan(m_db, span, &status)) return false;
    if (status.confirmedMatchId) {
        MarkRecordedMatchOnWriter(status.confirmedMatchId);
        m_accountStats.InvalidateAll();
        m_recapMatches.InvalidateAll();
        m_matchPage.InvalidateAll();
        m_recentMatches.InvalidateAll();
        m_streamingRecentMatches.InvalidateAll();
        m_lifetimeMmr.InvalidateAll();
        m_seasonSummaries.InvalidateAll();
        m_detailedStatsSummary.InvalidateAll();
        m_tournamentBracket.InvalidateAll();
    } else {
        const auto& account = span.front().account;
        m_recapMatches.Invalidate(account);
        m_seasonSummaries.Invalidate(account);
        m_matchPage.Invalidate(MatchPageAccount{account});
        m_recentMatches.Invalidate(account);
        m_streamingRecentMatches.Invalidate(account);
        m_lifetimeMmr.Invalidate(account);
    }
    m_insights.InvalidateAll();
    m_matchDetail.InvalidateAll();
    return true;
}

void DatabaseManager::AsyncApplyRatingSpan(std::vector<MatchRatingWrite> span) {
    if (span.empty()) return;
    if (!m_jobQueue.Enqueue([this, span = std::move(span)]() mutable {
            WriteStatus status;
            if (m_unsavedMatches.empty() && (ApplyRatingSpanOnWriter(span, status) || !status.retry)) return;
            DeferMatchWrite({std::move(span)});
        },
                            DbJobPriority::Critical))
        std::cerr << "[Database] Failed to enqueue rating span during shutdown.\n";
}

std::vector<RestorableRatingMatch> DatabaseManager::LoadOpenRatingWork() {
    auto read = ReadConnection();
    return repository::MatchRepository::LoadOpenRatingWork(read.Get());
}

std::vector<TrackedAccounts::RankObservation> DatabaseManager::LoadRatingObservations(
    const std::string& primaryId, const std::string& playlistKey, int64_t sinceUnix) {
    auto read = ReadConnection();
    return repository::TrackedAccountsRepository::LoadRatingObservations(read.Get(), primaryId, playlistKey, sinceUnix);
}

bool DatabaseManager::HasRankHistoryEstimates(const std::string& primaryId) {
    auto read = ReadConnection();
    return repository::HasRankHistoryEstimates(read.Get(), primaryId);
}

std::vector<MatchRatingWrite> DatabaseManager::RecoverRankHistory(
    const std::string& primaryId, const TrackedAccounts::RankHistoryByPlaylist& history) {
    auto lock = LockWriter();
    if (!m_db.IsOpen() || UnsavedMatchCount() != 0) return {};
    auto writes = repository::RecoverRankHistory(m_db, primaryId, history);
    if (writes.empty() || !repository::MatchRepository::ApplyRatingSpan(m_db, writes)) return {};
    InvalidateMatchHistory();
    return writes;
}

void DatabaseManager::InvalidateSessionInsights(const SessionRecap& recap) {
    const auto& account = recap.account.empty() ? recap.mmrOwnerPrimaryId : recap.account;
    if (account.empty() || recap.id > 0) {
        m_insights.InvalidateAll();
        m_recapMatches.InvalidateAll();
    } else {
        m_insights.Invalidate(account);
        m_recapMatches.Invalidate(account);
    }
}

int64_t DatabaseManager::SaveSession(const SessionRecap& recap, const SessionBackfillContext& backfill) {
    int64_t id = 0;
    PersistSession(recap, &backfill, false, false, &id);
    return id;
}

bool DatabaseManager::UpdateSession(const SessionRecap& recap, const SessionBackfillContext& backfill) {
    return PersistSession(recap, &backfill, true, false);
}

bool DatabaseManager::PersistSession(const SessionRecap& recap, const SessionBackfillContext* backfill,
                                     bool update, bool journaled, int64_t* insertedId) {
    bool needsBackfill;
    {
        auto lock = LockWriter();
        try {
            if (update) {
                if (!repository::SessionRepository::UpdateSession(m_db, recap, &m_sessionIdByGeneration, journaled)) return false;
            } else {
                const auto id = repository::SessionRepository::SaveSession(m_db, recap, &m_sessionIdByGeneration, journaled);
                if (id <= 0) return false;
                if (insertedId) *insertedId = id;
            }
        } catch (const sqlite::SqliteError& e) {
            std::cerr << "[Database] Failed to locate saved session: " << e.what() << "\n";
            return false;
        }
        InvalidateSessionInsights(recap);
        needsBackfill = backfill && repository::SessionRepository::HasUnlinkedMatches(m_db);
    }
    if (needsBackfill) BackfillSessions(*backfill);
    return true;
}

void DatabaseManager::SubmitSession(SessionRecap& recap, SessionBackfillContext* backfill, bool update) {
    if (!recap.valid && recap.Games() <= 0 && recap.id <= 0) return;
    if (m_unsavedMatches.empty() && PersistSession(recap, backfill, update, false)) return;
    std::optional<SessionBackfillContext> context;
    if (backfill) context.emplace(std::move(*backfill));
    DeferMatchWrite({database::PendingMatchWrite::Recap{std::move(recap), std::move(context), update}});
}

void DatabaseManager::AsyncSaveSession(SessionRecap recap, SessionBackfillContext backfill, std::vector<SessionRecap> others) {
    (void)m_jobQueue.Enqueue([this, r = std::move(recap), context = std::move(backfill), additional = std::move(others)]() mutable {
        // All accounts must be linked before backfill can claim unlinked matches
        for (auto& other : additional)
            SubmitSession(other, nullptr, false);
        SubmitSession(r, &context, false);
    },
                             DbJobPriority::Critical);
}

void DatabaseManager::AsyncUpdateSession(SessionRecap recap, SessionBackfillContext backfill) {
    (void)m_jobQueue.Enqueue([this, r = std::move(recap), context = std::move(backfill)]() mutable {
        SubmitSession(r, &context, true);
    },
                             DbJobPriority::Critical);
}

int DatabaseManager::BackfillSessions(const SessionBackfillContext& context, int chunkSize) {
    int totalCreated = 0;
    bool changed = false;
    {
        auto lock = LockWriter();
        changed = repository::SessionRepository::UpgradeUnversionedBackfills(m_db) > 0;
    }
    while (true) {
        bool moreRemaining = false;
        int linked = 0;
        {
            auto lock = LockWriter();
            totalCreated += repository::SessionRepository::BackfillSessionsChunk(
                m_db, chunkSize, moreRemaining, linked, context.preferredAccount, context.activeMatchGuids);
        }
        changed |= linked > 0;
        if (!moreRemaining || linked == 0) break;
    }
    if (changed) {
        m_insights.InvalidateAll();
        m_recapMatches.InvalidateAll();
    }
    return totalCreated;
}

std::vector<SessionRecap> DatabaseManager::ListSessions(const std::string& account, int offset, int limit) {
    if (account.empty()) return {};

    auto read = ReadConnection();
    return repository::SessionRepository::ListSessions(read.Get(), account, offset, limit);
}

SessionRecap DatabaseManager::GetSession(int64_t id) {
    if (id <= 0) return {};

    auto read = ReadConnection();
    return repository::SessionRepository::GetSession(read.Get(), id);
}

std::optional<PersonRecord> DatabaseManager::GetPlayerEncounterRecord(const std::string& account, const std::string& primaryId) {
    auto read = ReadConnection();
    return repository::HistoryRepository::GetPlayerEncounterRecord(read.Get(), account, primaryId);
}

void DatabaseManager::AsyncGetPlayerEncounterRecord(
    std::string account, std::string primaryId,
    std::function<void(const std::string&, const std::string&, const PersonRecord&)> complete) {
    if (primaryId.empty() || account.empty() || account == primaryId) return;
    (void)m_jobQueue.Enqueue([this, account = std::move(account), pid = std::move(primaryId), complete = std::move(complete)] {
        if (const auto record = GetPlayerEncounterRecord(account, pid)) complete(account, pid, *record);
    });
}

void DatabaseManager::GetPeopleRecords(const std::string& primaryId, std::vector<PersonRecord>& outPeople) {
    auto read = ReadConnection();
    repository::HistoryRepository::GetPeopleRecords(read.Get(), primaryId, outPeople);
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

bool DatabaseManager::ExportLocalData(LocalDataExport scope, std::string& exportPath, std::string& error) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) {
        error = "Database is not open.";
        return false;
    }
    return repository::TransferService::ExportLocalData(m_db, scope, exportPath, error);
}

std::shared_ptr<const LocalHistoryReview> DatabaseManager::ReviewLocalMatchHistory(std::string& error) {
    auto review = std::make_shared<LocalHistoryReview>();
    try {
        auto reader = ReadConnection();
        if (!reader.Get().IsOpen()) {
            error = "Database is not open.";
            return {};
        }
        review->records = repository::TransferService::ReviewLocalMatchHistory(reader.Get());
        review->unsavedMatches = UnsavedMatchCount();
    } catch (const std::exception& e) {
        error = e.what();
        return {};
    }
    review->copies = database::AutoBackup::ManagedCopies(m_dbPath, error);
    if (!error.empty()) return {};
    return review;
}

bool DatabaseManager::DeleteLocalMatchHistory(std::string& error, const LocalHistoryReview* reviewed) {
    return RunOnWriter([&] { return DeleteHistoryOnWriter(error, reviewed); }, error);
}

bool DatabaseManager::DeleteHistoryOnWriter(std::string& error, const LocalHistoryReview* reviewed) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) {
        error = "Database is not open.";
        return false;
    }
    bool filesCleared = false;
    try {
        sqlite::Transaction tx(m_db, sqlite::TransactionType::Immediate);
        if (reviewed && (reviewed->unsavedMatches != UnsavedMatchCount() ||
                         reviewed->records != repository::TransferService::ReviewLocalMatchHistory(m_db))) {
            error = "History changed since you opened the review. Check the new counts before deleting.";
            return false;
        }
        repository::TransferService::DeleteLocalMatchHistory(m_db);
        m_db.Execute("DELETE FROM Settings WHERE key='unsaved_match_writes_v1';");
        // Keep checklist completion, but never link it to a reused match ID.
        m_db.Execute("UPDATE Settings SET value='1' WHERE key='local_match_recorded';");
        error = database::AutoBackup::DeleteAll(m_dbPath, reviewed ? &reviewed->copies : nullptr);
        if (!error.empty()) return false;
        filesCleared = true;
        if (m_summaries && !m_summaries->ClearMatchHistory()) {
            error = "Automatic file cleanup finished, but OmniStats couldn't clear match-summaries.json. Check free space and write access, then retry.";
            return false;
        }
        tx.Commit();
    } catch (const std::exception& e) {
        error = filesCleared ? std::string("Automatic file cleanup finished, but the database couldn't save the deletion. ") + e.what() : e.what();
        return false;
    }
    if (HasRecordedMatch()) m_firstRecordedMatchId.store(-1, std::memory_order_relaxed);
    m_recoveredMatches.clear();
    m_recoveredFirstResult = false;
    m_unsavedMatches.clear();
    m_unsavedMatchCount.store(0, std::memory_order_relaxed);
    m_jobQueue.ScheduleRetry({}, {});
    m_historyOverlay.Clear();
    m_sessionIdByGeneration.clear();
    m_accountStats.DiscardAndRefresh();
    m_detailedStatsSummary.DiscardAndRefresh();
    m_tournamentBracket.DiscardAndRefresh();
    m_seasonSummaries.DiscardAndRefresh();
    m_insights.DiscardAndRefresh();
    m_recapMatches.DiscardAndRefresh();
    m_matchPage.DiscardAndRefresh();
    m_matchDetail.DiscardAndRefresh();
    m_recentMatches.DiscardAndRefresh();
    m_streamingRecentMatches.DiscardAndRefresh();
    m_lifetimeMmr.DiscardAndRefresh();
    m_playerScout.DiscardAndRefresh();
    return true;
}

DbMergeResult DatabaseManager::MergeDatabase(const std::string& sourceDbPath) {
    auto lock = LockWriter();
    if (!m_db.IsOpen()) {
        return DbMergeResult{.success = false, .error = "Database is not open."};
    }
    auto result = repository::TransferService::MergeDatabase(m_db, sourceDbPath, m_dbPath);
    if (result.matchesCommitted) {
        InvalidateHistoryStats();
        m_insights.InvalidateAll();
        m_recentMatches.InvalidateAll();
        m_streamingRecentMatches.InvalidateAll();
        m_lifetimeMmr.InvalidateAll();
    }
    if (result.success || result.matchesCommitted) {
        m_recapMatches.InvalidateAll();
        m_matchPage.InvalidateAll();
        m_matchDetail.InvalidateAll();
    }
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
    (void)m_jobQueue.Enqueue([this, path = std::move(playerCounterPath), ids = std::move(localAccounts)]() {
        const int players = CountDejaVuOffer(path);
        if (players <= 0) return;
        std::vector<std::pair<std::string, std::string>> accounts;
        for (const auto& id : ids) {
            if (id.empty() || id.rfind("Unknown|", 0) == 0) continue;
            if (std::any_of(accounts.begin(), accounts.end(), [&](const auto& account) { return account.first == id; })) continue;
            if (auto name = FindLatestPlayerName(id)) accounts.emplace_back(id, std::move(*name));
        }
        std::lock_guard lock(m_dejaVuMutex);
        m_dejaVuOffer = DejaVuOffer{path.string(), players, std::move(accounts)};
    });
}

bool DatabaseManager::HasDejaVuOffer(bool allowUnnamedAccount) const {
    std::lock_guard lock(m_dejaVuMutex);
    return m_dejaVuOffer && (allowUnnamedAccount || !m_dejaVuOffer->accounts.empty());
}

std::optional<DejaVuOffer> DatabaseManager::TakeDejaVuOffer(bool allowUnnamedAccount) {
    std::lock_guard lock(m_dejaVuMutex);
    if (m_dejaVuOffer && (allowUnnamedAccount || !m_dejaVuOffer->accounts.empty()))
        return std::exchange(m_dejaVuOffer, std::nullopt);
    return std::nullopt;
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
    m_insights.Invalidate(account);
    m_matchDetail.InvalidateAll();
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

bool DatabaseManager::GetMatchDetail(int64_t matchId, MatchDetail& outDetail, const std::string& accountPrimaryId) {
    auto read = ReadConnection();
    return repository::HistoryRepository::GetMatchDetail(read.Get(), matchId, outDetail, accountPrimaryId);
}

bool DatabaseManager::GetMatchDetailByGuid(const std::string& matchGuid, MatchDetail& outDetail, const std::string& accountPrimaryId) {
    auto read = ReadConnection();
    return repository::HistoryRepository::GetMatchDetailByGuid(read.Get(), matchGuid, outDetail, accountPrimaryId);
}

std::optional<int> DatabaseManager::ApplyReplayBoost(const ReplayBoostReport& report) {
    if (report.matchGuid.empty()) return 0;
    auto lock = LockWriter();
    if (!m_db.IsOpen()) return std::nullopt;
    try {
        sqlite::Statement select(m_db, R"(
            SELECT a.match_id, a.data, m.match_guid, COALESCE(m.rating_owner,
                (SELECT primary_id FROM MatchPlayers WHERE match_id = m.id ORDER BY id LIMIT 1))
            FROM MatchAnalytics a JOIN Matches m ON m.id = a.match_id
            WHERE m.match_guid = ?1 COLLATE NOCASE;
        )");
        select.Bind(1, report.matchGuid);
        int applied = 0;
        std::vector<std::pair<int64_t, std::string>> updates;
        while (select.Step()) {
            auto analytics = MatchAnalyticsFromJson(nlohmann::json::parse(select.Get<std::string>(1), nullptr, false));
            if (!analytics) continue;
            const int changed = ::ApplyReplayBoost(*analytics, report);
            if (m_summaries) {
                // MatchRepository inserts the local player first even without a rating capture.
                const auto owner = select.Get<std::string>(3);
                const auto* me = analytics->FindPlayer(owner);
                m_summaries->OnReplayAnalyzed(select.Get<std::string>(2), owner, me && me->car ? &*me->car : nullptr);
            }
            if (changed == 0) continue;
            applied += changed;
            updates.emplace_back(select.Get<int64_t>(0), MatchAnalyticsToJson(*analytics).dump());
        }
        for (const auto& [matchId, data] : updates) {
            sqlite::Statement update(m_db, "UPDATE MatchAnalytics SET data = ?2 WHERE match_id = ?1;");
            update.Bind(1, matchId);
            update.Bind(2, data);
            update.Execute();
        }
        if (applied > 0) {
            m_insights.InvalidateAll();
            m_matchDetail.InvalidateAll();
            m_seasonSummaries.InvalidateAll();
        }
        return applied;
    } catch (const std::exception& e) {
        std::cerr << "[Database] Failed to apply replay boost pickups: " << e.what() << "\n";
        return std::nullopt;
    }
}

std::vector<ReplayAnalysisTarget> DatabaseManager::ListReplaysNeedingAnalysis(int version, int limit, int64_t beforeId) {
    auto read = ReadConnection();
    try {
        return repository::ReplayRepository::ListReplaysNeedingAnalysis(read.Get(), version, limit, beforeId);
    } catch (const std::exception& e) {
        std::cerr << "[Database] Failed to list replays for analysis: " << e.what() << "\n";
        return {};
    }
}

bool DatabaseManager::MarkReplayAnalyzed(int64_t id, int version, const std::string& matchGuid) {
    auto lock = LockWriter();
    try {
        if (!repository::ReplayRepository::MarkReplayAnalyzed(m_db, id, version, matchGuid)) return false;
        const auto detail = m_matchDetail.Read().value;
        if (detail && !matchGuid.empty() && _stricmp(matchGuid.c_str(), detail->matchGuid.c_str()) == 0)
            m_matchDetail.InvalidateAll();
        return true;
    } catch (const std::exception& e) {
        std::cerr << "[Database] Failed to mark replay analyzed: " << e.what() << "\n";
        return false;
    }
}

bool DatabaseManager::HasMatchAnalytics(const std::string& matchGuid) {
    auto read = ReadConnection();
    return repository::ReplayRepository::HasMatchAnalytics(read.Get(), matchGuid);
}

bool DatabaseManager::RecordDiscoveredReplay(const std::string& filePath, const std::string& fileName, const std::string& matchGuid,
                                             const std::string& initialState, const std::string& error,
                                             const std::string& destinationFingerprint, const std::string& visibility) {
    auto lock = LockWriter();
    if (!repository::ReplayRepository::RecordDiscoveredReplay(m_db, filePath, fileName, matchGuid, initialState, error,
                                                              destinationFingerprint, visibility)) return false;
    if (initialState != "skipped") ++m_replayQueueRevision;
    return true;
}

bool DatabaseManager::UpdateReplayUploadState(int64_t id, const std::string& state, int attempts, int64_t nextAttemptAt, int lastHttpStatus,
                                              const std::string& lastError, const std::string& ballchasingId, const std::string& ballchasingUrl,
                                              const std::string& cooldownReason) {
    auto lock = LockWriter();
    if (!repository::ReplayRepository::UpdateReplayUploadState(m_db, id, state, attempts, nextAttemptAt, lastHttpStatus, lastError,
                                                               ballchasingId, ballchasingUrl, cooldownReason)) return false;
    if (!ballchasingUrl.empty()) {
        m_matchPage.InvalidateAll();
        m_matchDetail.InvalidateAll();
    }
    return true;
}

bool DatabaseManager::SetReplayUploading(const ReplayUploadRecord& record) {
    auto lock = LockWriter();
    return repository::ReplayRepository::SetReplayUploading(m_db, record);
}

bool DatabaseManager::PauseReplayUploadsForReview(const std::string& destinationFingerprint, const std::string& visibility) {
    auto lock = LockWriter();
    return repository::ReplayRepository::PauseReplayUploadsForReview(m_db, destinationFingerprint, visibility);
}

bool DatabaseManager::ResolveReplayReview(int64_t id, const std::string& destinationFingerprint) {
    auto lock = LockWriter();
    if (!repository::ReplayRepository::ResolveReplayReview(m_db, id, destinationFingerprint)) return false;
    ++m_replayQueueRevision;
    return true;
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

ReplayUploadStatus DatabaseManager::GetReplayUploadStatus(const std::string& destinationFingerprint) {
    auto read = ReadConnection();
    return repository::ReplayRepository::GetReplayUploadStatus(read.Get(), destinationFingerprint);
}

void DatabaseManager::AsyncRetryFailedReplayUploads() {
    if (!m_jobQueue.Enqueue([this] {
            auto lock = LockWriter();
            if (repository::ReplayRepository::RetryFailedReplayUploads(m_db))
                ++m_replayQueueRevision;
            else
                std::cerr << "[Database] Failed to retry replay uploads.\n";
        },
                            DbJobPriority::Critical)) {
        std::cerr << "[Database] Failed to enqueue replay upload retry.\n";
    }
}

std::optional<ReplayMatchInfo> DatabaseManager::QueryMatchReplayInfo(const std::string& matchGuid) {
    auto read = ReadConnection();
    return repository::ReplayRepository::QueryMatchReplayInfo(read.Get(), matchGuid);
}

bool DatabaseManager::SetReplayMatchGuid(int64_t id, const std::string& matchGuid) {
    auto lock = LockWriter();
    if (!repository::ReplayRepository::SetReplayMatchGuid(m_db, id, matchGuid)) return false;
    m_matchDetail.InvalidateAll();
    return true;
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
        m_playerNotes.PublishTagUpdated(requestId, ok, error, id, std::move(tags));
    },
                             DbJobPriority::Critical);
}

std::optional<PlayerScoutProfile> DatabaseManager::GetPlayerScoutProfile(const std::string& account, const std::string& playerId) {
    auto read = ReadConnection();
    return repository::PlayerNotesRepository::GetPlayerScoutProfile(read.Get(), account, playerId);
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

        m_playerNotes.PublishLoaded(!notes.has_value(), std::move(notesMap), std::move(tagsMap));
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
        m_playerNotes.PublishNoteSaved(requestId, ok, error, id, text, name, now);
    },
                             DbJobPriority::Critical);
}

void DatabaseManager::AsyncDeletePlayerNote(PlayerNotes::Identity identity, uint64_t requestId) {
    (void)m_jobQueue.Enqueue([this, id = std::move(identity), requestId]() {
        std::string error;
        const bool ok = DeletePlayerNote(id, &error);
        m_playerNotes.PublishNoteDeleted(requestId, ok, error, id);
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
    if (!m_jobQueue.Enqueue([this, k = key, v = std::move(value)]() {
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

std::optional<OmniStats::SeasonWrapped::Payload> DatabaseManager::GetSeasonWrappedPayload(const std::string& primaryId, const SeasonSummary& summary) {
    auto read = ReadConnection();
    return repository::SeasonRepository::GetWrappedPayload(read.Get(), primaryId, summary);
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
