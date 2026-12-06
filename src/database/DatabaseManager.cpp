#include "DatabaseManager.hpp"
#include "DatabaseDetail.hpp"
#include "database/repository/HistoryRepository.hpp"
#include "database/repository/MatchRepository.hpp"
#include "database/repository/MatchRatingAttributions.hpp"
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
#include "core/effects/SideEffects.hpp"
#include "network/telemetry/TelemetryManager.hpp"

#include <algorithm>
#include <chrono>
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
    bool RatingFactPublished(const repository::MatchRatingAttribution& actual, const repository::MatchRatingAttribution& accepted) {
        if (actual.ratingKey != accepted.ratingKey) return false;
        if (actual.coverage == repository::RatingCoverage::Covered && accepted.coverage == repository::RatingCoverage::Open &&
            accepted.post.state != repository::RatingSideState::Observed) return true;
        const auto actualDelta = repository::MatchRatingDelta(actual);
        const auto acceptedDelta = repository::MatchRatingDelta(accepted);
        return actual.segment == accepted.segment && actual.ordinal == accepted.ordinal && actual.coverage == accepted.coverage &&
               actual.post == accepted.post && actualDelta.has_value() == acceptedDelta.has_value() &&
               (!actualDelta || (actualDelta->value == acceptedDelta->value && actualDelta->estimated == acceptedDelta->estimated));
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
        m_initializationError = "This database uses schema version " + std::to_string(version) +
                                ", which is newer than this version of OmniStats supports. Update OmniStats to open it.";
        m_db.Close();
        return false;
    }
    repository::Migrations::BackupBeforeUpgrade(m_db, version);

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
    m_hasStatsTables = repository::Migrations::HasStatsTables(m_db);
    repository::Migrations::RepairArenaNames(m_db);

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

void DatabaseManager::SaveMatch(const MatchSaveSnapshot& snapshot, const std::optional<SessionBackfillContext>& backfill) {
    std::shared_ptr<TelemetryManager> telemetry;
    bool needsBackfill = false;
    {
        auto lock = LockWriter();
        using Outcome = repository::MatchRepository::SaveOutcome;
        const auto outcome = repository::MatchRepository::SaveMatch(m_db, snapshot, m_hasStatsTables);
        if (outcome == Outcome::Inserted) {
            telemetry = m_telemetry;
            const auto* playlist = PlaylistMetadata::Find(snapshot.playlistId);
            const bool affectsSeason = !PlaylistMetadata::HasAuthoritativeId(snapshot.playlistId) ||
                                       (playlist && playlist->playlistClass == PlaylistMetadata::PlaylistClass::Ranked);
            for (const auto& [id, player] : snapshot.roster) {
                if (player.primaryId.empty()) continue;
                m_recentMatches.Invalidate(player.primaryId);
                m_lifetimeMmr.Invalidate(player.primaryId);
                if (!snapshot.resultPending) {
                    m_accountStats.Invalidate(player.primaryId);
                    m_insights.Invalidate(player.primaryId);
                    m_matchPage.Invalidate(MatchPageAccount{player.primaryId});
                    if (affectsSeason) m_seasonSummaries.Invalidate(player.primaryId);
                }
            }
        } else if (outcome == Outcome::Confirmed) {
            // Confirmation uses the original saved roster, which can differ from this snapshot.
            m_accountStats.InvalidateAll();
            m_insights.InvalidateAll();
            m_matchPage.InvalidateAll();
        }
        needsBackfill = backfill && ((outcome == Outcome::Inserted && !snapshot.resultPending) || outcome == Outcome::Confirmed);
        if (outcome == Outcome::Confirmed || outcome == Outcome::Removed) {
            m_seasonSummaries.InvalidateAll();
            m_recentMatches.InvalidateAll();
            m_lifetimeMmr.InvalidateAll();
        }
        if (outcome == Outcome::Inserted || outcome == Outcome::Confirmed || outcome == Outcome::Removed) {
            if (m_hasStatsTables) m_detailedStatsSummary.InvalidateAll();
            m_tournamentBracket.InvalidateAll();
        }
        if (outcome == Outcome::Inserted || outcome == Outcome::Confirmed || outcome == Outcome::Removed)
            m_matchDetail.InvalidateAll();
    }
    // Run before another queued save can write matches outside the captured GUIDs.
    if (needsBackfill) BackfillSessions(*backfill);
    if (telemetry) {
        try {
            telemetry->RecordMatchTracked();
        } catch (const std::exception& e) {
            std::cerr << "[Database] Failed to record tracked match telemetry: " << e.what() << "\n";
        }
    }
}

void DatabaseManager::AcceptHistoryEffects(const SideEffects& effects) {
    std::lock_guard lock(m_historyOverlayMutex);
    const auto publish = [&](std::vector<HistoryFact>& facts, size_t cap) {
        bool changed = false;
        const auto factFor = [&](const std::string& account, const std::string& guid) -> HistoryFact& {
            auto it = std::find_if(facts.begin(), facts.end(), [&](const auto& fact) {
                return fact.account == account && fact.guid == guid;
            });
            if (it == facts.end()) {
                facts.push_back({.account = account, .guid = guid});
                it = std::prev(facts.end());
            }
            changed = true;
            return *it;
        };
        const auto capture = [&](const MatchSaveSnapshot& match) {
            if (match.matchGuid.empty() || match.myPrimaryId.empty()) return;
            auto& fact = factFor(match.myPrimaryId, match.matchGuid);
            fact.endedAtUnixMs = match.endedAtUnixMs;
            fact.key = PlaylistMetadata::MmrKey(match.playlistId);
            if (!match.validResult) {
                fact.voided = true;
                return;
            }
            SessionMatchSummary summary;
            summary.account = match.myPrimaryId;
            summary.matchGuid = match.matchGuid;
            const auto* playlist = PlaylistMetadata::Find(match.playlistId);
            summary.ranked = playlist && (playlist->playlistClass == PlaylistMetadata::PlaylistClass::Ranked ||
                                          playlist->playlistClass == PlaylistMetadata::PlaylistClass::Tournament);
            summary.mode = playlist ? (playlist->playlistClass == PlaylistMetadata::PlaylistClass::Casual ? "Casual" : playlist->displayName)
                                    : "Unknown Playlist (" + std::to_string(match.playlistId) + ")";
            summary.ourScore = match.score[match.myTeam == 1 ? 1 : 0];
            summary.theirScore = match.score[match.myTeam == 1 ? 0 : 1];
            summary.endedAtUnixMs = match.endedAtUnixMs;
            summary.endedAtUnix = match.endedAtUnixMs / 1000;
            summary.pendingTrackerConfirmation = match.resultPending;
            summary.win = !match.resultPending && match.myTeam == match.winnerTeam;
            fact.capture = std::move(summary);
            if (!match.resultPending) fact.win = fact.capture->win;
            if (match.localRating) fact.rating = match.localRating;
            fact.voided = false;
        };
        if (effects.provisionalSaveSnapshot) capture(*effects.provisionalSaveSnapshot);
        if (effects.saveMatch) capture(effects.saveSnapshot);
        for (const auto& match : effects.additionalMatchSaves)
            capture(match);
        if (effects.resolvedDestroyedMatch && (!effects.saveMatch || !effects.saveSnapshot.validResult)) {
            const auto& resolved = *effects.resolvedDestroyedMatch;
            if (!resolved.account.empty() && !resolved.matchGuid.empty()) {
                auto& fact = factFor(resolved.account, resolved.matchGuid);
                fact.voided = true;
                fact.endedAtUnixMs = resolved.endedAtUnixMs;
            }
        }
        for (const auto& span : effects.ratingSpans) {
            for (const auto& write : span) {
                if (write.account.empty() || write.matchGuid.empty()) continue;
                auto& fact = factFor(write.account, write.matchGuid);
                fact.rating = write.attribution;
                fact.key = write.attribution.ratingKey;
                if (write.endedAtUnixMs > 0) fact.endedAtUnixMs = write.endedAtUnixMs;
                if (write.confirmedWin)
                    fact.win = write.confirmedWin;
                else if (write.outcome)
                    fact.win = write.outcome;
            }
        }
        if (facts.size() > cap) {
            std::stable_sort(facts.begin(), facts.end(), [](const auto& a, const auto& b) {
                return a.endedAtUnixMs < b.endedAtUnixMs;
            });
            facts.erase(facts.begin(), facts.end() - static_cast<std::ptrdiff_t>(cap));
        }
        return changed;
    };
    if (publish(m_recentFacts, kPreviousGamesMaxLimit)) ++m_recentFactRevision;
    if (publish(m_lifetimeFacts, kVisibleLifetimeGraphMatches)) ++m_lifetimeFactRevision;
}

database::ReadSnapshot<std::vector<SessionMatchSummary>> DatabaseManager::RecentHistory(RecentMatchesKey::View key) {
    const auto saved = m_recentMatches.Use(RecentMatchesKey::View{key.account, key.limit + kPreviousGamesMaxLimit});
    std::lock_guard lock(m_historyOverlayMutex);
    if (!m_recentProjectionKey || m_recentProjectionKey->account != key.account) {
        std::erase_if(m_recentFacts, [&](const auto& fact) { return fact.account != key.account; });
        ++m_recentFactRevision;
    }
    if (m_recentProjectionKey && *m_recentProjectionKey == key && m_recentProjectedFactRevision == m_recentFactRevision &&
        m_recentSavedRevision == saved.revision) return m_recentProjection;
    m_recentProjectionKey.emplace(key);
    m_recentSavedRevision = saved.revision;
    auto rows = saved.value ? *saved.value : std::vector<SessionMatchSummary>{};
    const auto applyFact = [](SessionMatchSummary& row, const HistoryFact& fact) {
        if (fact.win) {
            row.win = *fact.win;
            row.pendingTrackerConfirmation = false;
        }
        if (row.pendingTrackerConfirmation) {
            row.win = false;
            row.mmr = 0;
            row.mmrStatus = HistoryRatingStatus::Unknown;
            row.mmrEstimated = false;
            row.mmrDelta.reset();
            row.mmrDeltaStatus = HistoryRatingStatus::Unknown;
        } else if (fact.rating) {
            repository::HistoryRepository::ProjectRecentRating(row, *fact.rating);
        } else if (row.nativeRating) {
            repository::HistoryRepository::ProjectRecentRating(row, *row.nativeRating);
        }
    };
    const auto matchesFact = [&](const SessionMatchSummary& row, const HistoryFact& fact) {
        if (fact.voided) return false;
        if (fact.win && (row.pendingTrackerConfirmation || row.win != *fact.win)) return false;
        if (fact.capture && !fact.capture->pendingTrackerConfirmation &&
            (row.pendingTrackerConfirmation || row.ourScore != fact.capture->ourScore || row.theirScore != fact.capture->theirScore))
            return false;
        if (!fact.rating || (row.pendingTrackerConfirmation && !fact.win)) return true;
        if (!row.nativeRating) return false;
        return RatingFactPublished(*row.nativeRating, *fact.rating);
    };
    for (auto it = m_recentFacts.begin(); it != m_recentFacts.end();) {
        const auto& fact = *it;
        if (fact.account != key.account) {
            ++it;
            continue;
        }
        auto row = std::find_if(rows.begin(), rows.end(), [&](const auto& candidate) {
            return !candidate.matchGuid.empty() && candidate.matchGuid == fact.guid;
        });
        if (row != rows.end() && matchesFact(*row, fact)) {
            it = m_recentFacts.erase(it);
            continue;
        }
        if (fact.voided) {
            if (row != rows.end()) rows.erase(row);
        } else if (row != rows.end()) {
            if (fact.capture) {
                const auto id = row->matchId;
                auto native = std::move(row->nativeRating);
                *row = *fact.capture;
                row->matchId = id;
                row->nativeRating = std::move(native);
            }
            applyFact(*row, fact);
        } else if (fact.capture) {
            auto summary = *fact.capture;
            applyFact(summary, fact);
            rows.insert(rows.begin(), std::move(summary));
        }
        ++it;
    }
    std::stable_sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        if (a.endedAtUnixMs != b.endedAtUnixMs) return a.endedAtUnixMs > b.endedAtUnixMs;
        if (a.matchId == 0 || b.matchId == 0) return a.matchId == 0 && b.matchId != 0;
        return a.matchId > b.matchId;
    });
    if (rows.size() > static_cast<size_t>(key.limit)) rows.resize(key.limit);
    m_recentProjectedFactRevision = m_recentFactRevision;
    m_recentProjection.state = saved.state;
    ++m_recentProjection.revision;
    m_recentProjection.value = saved.value || !rows.empty() ? std::make_shared<const std::vector<SessionMatchSummary>>(std::move(rows)) : nullptr;
    return m_recentProjection;
}

database::ReadSnapshot<LifetimeMmrSeries> DatabaseManager::LifetimeHistory(LifetimeMmrKey::View key) {
    const auto saved = m_lifetimeMmr.Use(key);
    std::lock_guard lock(m_historyOverlayMutex);
    if (!m_lifetimeProjectionKey || m_lifetimeProjectionKey->account != key.account) {
        std::erase_if(m_lifetimeFacts, [&](const auto& fact) { return fact.account != key.account; });
        ++m_lifetimeFactRevision;
    }
    if (m_lifetimeProjectionKey && *m_lifetimeProjectionKey == key && m_lifetimeProjectedFactRevision == m_lifetimeFactRevision &&
        m_lifetimeSavedRevision == saved.revision) return m_lifetimeProjection;
    m_lifetimeProjectionKey.emplace(key);
    m_lifetimeSavedRevision = saved.revision;
    m_lifetimeProjectedFactRevision = m_lifetimeFactRevision;
    m_lifetimeProjection.state = saved.state;
    ++m_lifetimeProjection.revision;
    if (std::none_of(m_lifetimeFacts.begin(), m_lifetimeFacts.end(), [&](const auto& fact) { return fact.account == key.account; })) {
        m_lifetimeProjection.value = saved.value;
        return m_lifetimeProjection;
    }

    auto records = saved.value ? saved.value->records : std::vector<LifetimeMmrRecord>{};
    bool overlaid = false;
    for (auto it = m_lifetimeFacts.begin(); it != m_lifetimeFacts.end();) {
        const auto& fact = *it;
        if (fact.account != key.account) {
            ++it;
            continue;
        }
        auto record = std::find_if(records.begin(), records.end(), [&](const auto& candidate) {
            return !candidate.guid.empty() && candidate.guid == fact.guid;
        });
        const auto published = [&](const LifetimeMmrRecord& row) {
            if (fact.voided || (fact.win && row.pending)) return false;
            if (row.pending) return !fact.win && (!fact.capture || fact.capture->pendingTrackerConfirmation);
            if (!fact.rating) return true;
            if (!row.rating) return false;
            return RatingFactPublished(*row.rating, *fact.rating);
        };
        if (record != records.end() && published(*record)) {
            it = m_lifetimeFacts.erase(it);
            continue;
        }
        if (fact.voided) {
            if (record != records.end()) {
                records.erase(record);
                overlaid = true;
            }
        } else {
            if (record == records.end() && (fact.capture || (fact.rating && fact.endedAtUnixMs > 0))) {
                records.push_back({.guid = fact.guid, .key = fact.key, .endedAtUnixMs = fact.endedAtUnixMs, .pending = !fact.win});
                record = std::prev(records.end());
            }
            if (record != records.end()) {
                if (fact.win) record->pending = false;
                if (fact.rating) repository::HistoryRepository::ProjectLifetimeRating(*record, *fact.rating);
                overlaid = true;
            }
        }
        ++it;
    }
    if (!overlaid) {
        m_lifetimeProjection.value = saved.value;
        return m_lifetimeProjection;
    }
    std::stable_sort(records.begin(), records.end(), [](const auto& a, const auto& b) {
        if (a.endedAtUnixMs != b.endedAtUnixMs) return a.endedAtUnixMs < b.endedAtUnixMs;
        if (a.matchId == 0 || b.matchId == 0) return a.matchId != 0 && b.matchId == 0;
        return a.matchId < b.matchId;
    });
    m_lifetimeProjection.value = std::make_shared<const LifetimeMmrSeries>(
        repository::HistoryRepository::ProjectLifetimeHistory(std::move(records), key.playlist));
    return m_lifetimeProjection;
}

void DatabaseManager::AsyncSaveMatch(MatchSaveSnapshot snapshot, std::optional<SessionBackfillContext> backfill) {
    if (!m_jobQueue.Enqueue([this, snap = std::move(snapshot), context = std::move(backfill)] {
            SaveMatch(snap, context);
        },
                            DbJobPriority::Critical)) {
        std::cerr << "[Database] Failed to enqueue match save during shutdown.\n";
    }
}

bool DatabaseManager::ApplyRatingSpan(std::span<const MatchRatingWrite> span) {
    auto lock = LockWriter();
    if (!m_db.IsOpen() || !repository::MatchRepository::ApplyRatingSpan(m_db, span)) return false;
    if (std::any_of(span.begin(), span.end(), [](const auto& write) { return write.confirmedWin.has_value(); })) {
        m_accountStats.InvalidateAll();
        m_matchPage.InvalidateAll();
        m_recentMatches.InvalidateAll();
        m_lifetimeMmr.InvalidateAll();
        m_seasonSummaries.InvalidateAll();
        if (m_hasStatsTables) m_detailedStatsSummary.InvalidateAll();
        m_tournamentBracket.InvalidateAll();
    } else {
        const auto& account = span.front().account;
        m_seasonSummaries.Invalidate(account);
        m_matchPage.Invalidate(MatchPageAccount{account});
        m_recentMatches.Invalidate(account);
        m_lifetimeMmr.Invalidate(account);
    }
    m_insights.InvalidateAll();
    m_matchDetail.InvalidateAll();
    return true;
}

void DatabaseManager::AsyncApplyRatingSpan(std::vector<MatchRatingWrite> span) {
    if (span.empty()) return;
    if (!m_jobQueue.Enqueue([this, span = std::move(span)] { ApplyRatingSpan(span); }, DbJobPriority::Critical))
        std::cerr << "[Database] Failed to enqueue rating span during shutdown.\n";
}

std::vector<RestorableRatingMatch> DatabaseManager::LoadOpenRatingWork() {
    auto read = ReadConnection();
    return repository::MatchRepository::LoadOpenRatingWork(read.Get());
}

void DatabaseManager::InvalidateSessionInsights(const SessionRecap& recap) {
    const auto& account = recap.account.empty() ? recap.mmrOwnerPrimaryId : recap.account;
    if (account.empty() || recap.id > 0)
        m_insights.InvalidateAll();
    else
        m_insights.Invalidate(account);
}

int64_t DatabaseManager::SaveSession(const SessionRecap& recap, const SessionBackfillContext& backfill) {
    int64_t id;
    bool needsBackfill = false;
    {
        auto lock = LockWriter();
        id = repository::SessionRepository::SaveSession(m_db, recap, &m_sessionIdByGeneration);
        if (id > 0) {
            needsBackfill = repository::SessionRepository::HasUnlinkedMatches(m_db);
            InvalidateSessionInsights(recap);
        }
    }
    if (needsBackfill) BackfillSessions(backfill);
    return id;
}

void DatabaseManager::AsyncSaveSession(SessionRecap recap, SessionBackfillContext backfill) {
    (void)m_jobQueue.Enqueue([this, r = std::move(recap), context = std::move(backfill)] {
        SaveSession(r, context);
    },
                             DbJobPriority::Critical);
}

bool DatabaseManager::UpdateSession(const SessionRecap& recap, const SessionBackfillContext& backfill) {
    bool needsBackfill;
    {
        auto lock = LockWriter();
        if (!repository::SessionRepository::UpdateSession(m_db, recap, &m_sessionIdByGeneration)) return false;
        needsBackfill = repository::SessionRepository::HasUnlinkedMatches(m_db);
        InvalidateSessionInsights(recap);
    }
    if (needsBackfill) BackfillSessions(backfill);
    return true;
}

void DatabaseManager::AsyncUpdateSession(SessionRecap recap, SessionBackfillContext backfill) {
    (void)m_jobQueue.Enqueue([this, r = std::move(recap), context = std::move(backfill)] {
        UpdateSession(r, context);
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
    if (changed) m_insights.InvalidateAll();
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
        {
            std::lock_guard overlayLock(m_historyOverlayMutex);
            m_recentFacts.clear();
            m_lifetimeFacts.clear();
            ++m_recentFactRevision;
            ++m_lifetimeFactRevision;
        }
        m_sessionIdByGeneration.clear();
        InvalidateHistoryStats();
        m_insights.InvalidateAll();
        m_matchPage.InvalidateAll();
        m_matchDetail.InvalidateAll();
        m_recentMatches.InvalidateAll();
        m_lifetimeMmr.InvalidateAll();
    }
    return ok;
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
        m_lifetimeMmr.InvalidateAll();
    }
    if (result.success || result.matchesCommitted) {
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
    if (!repository::ReplayRepository::UpdateReplayUploadState(m_db, id, state, attempts, nextAttemptAt, lastHttpStatus, lastError, ballchasingId, ballchasingUrl)) return false;
    if (!ballchasingUrl.empty()) {
        m_matchPage.InvalidateAll();
        m_matchDetail.InvalidateAll();
    }
    return true;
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
