#pragma once
class SummaryService;

#include "AcceptedHistoryOverlay.hpp"
#include "DatabaseTypes.hpp"
#include "HistoryReadTypes.hpp"
#include "InsightsReadTypes.hpp"
#include "PendingMatchWrite.hpp"
#include "ReadModel.hpp"
#include "ReaderPool.hpp"
#include "RenderThreadGuard.hpp"
#include "StatsReadTypes.hpp"
#include "core/accounts/TrackedAccounts.hpp"
#include "core/game/SeasonCalendar.hpp"
#include "core/game/SeasonWrapped.hpp"
#include "core/game/ReplayBoost.hpp"
#include "core/tournaments/TournamentSchedule.hpp"
#include "core/state/MatchSaveSnapshot.hpp"
#include "core/state/SessionTypes.hpp"
#include "core/state/store/PlayerNotesStore.hpp"
#include "core/accounts/PlayerNotes.hpp"
#include "core/accounts/PlayerScout.hpp"
#include "database/repository/MatchRepository.hpp"
#include "database/repository/TransferService.hpp"
#include "database/sqlite/Connection.hpp"
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct TournamentBracketKey {
    struct View {
        std::string_view account;
        int64_t startUnix;
        int64_t secondChanceUnix;
        std::string_view observedMatchGuid;
    };

    explicit TournamentBracketKey(View key)
        : account(key.account), startUnix(key.startUnix), secondChanceUnix(key.secondChanceUnix),
          observedMatchGuid(key.observedMatchGuid) {}

    bool operator==(const TournamentBracketKey&) const = default;
    bool operator==(View key) const {
        return startUnix == key.startUnix && secondChanceUnix == key.secondChanceUnix &&
               account == key.account && observedMatchGuid == key.observedMatchGuid;
    }

    std::string account;
    int64_t startUnix;
    int64_t secondChanceUnix;
    std::string observedMatchGuid;
};

struct DejaVuOffer {
    std::string path;
    int players;
    std::vector<std::pair<std::string, std::string>> accounts;
};

struct PlayerScoutKey {
    std::string account;
    std::string playerId;
    bool operator==(const PlayerScoutKey&) const = default;
};

struct LocalHistoryReview {
    database::repository::HistoryReview records;
    int unsavedMatches = 0;
    std::vector<std::string> copies;
};

class DatabaseManager {
  public:
    DatabaseManager();
    ~DatabaseManager();
    void SuppressReadModelRefreshes() {
        m_jobQueue.SuppressRefreshes();
    }
    void StopAndDrain() {
        m_jobQueue.StopAndDrain();
    }

    void SetTelemetryManager(std::shared_ptr<TelemetryManager> tm);
    void SetSummaryService(std::shared_ptr<SummaryService> summaries) {
        auto lock = LockWriter();
        m_summaries = std::move(summaries);
    }
    DatabaseManager(const DatabaseManager&) = delete;
    DatabaseManager& operator=(const DatabaseManager&) = delete;
    [[nodiscard]] bool Initialize(const std::string& dbPath, std::string preferredAccount = {});
    const std::string& InitializationError() const noexcept {
        return m_initializationError;
    }
    bool RequiresNewerVersion() const noexcept {
        return m_requiresNewerVersion;
    }

    // A committed local result, independent of imported history and subsequent deletion.
    bool HasRecordedMatch() const noexcept {
        return m_firstRecordedMatchId.load(std::memory_order_relaxed) != 0;
    }
    int64_t FirstRecordedMatchId() const noexcept {
        const auto id = m_firstRecordedMatchId.load(std::memory_order_relaxed);
        return id > 0 ? id : 0;
    }
    bool SaveMatch(const MatchSaveSnapshot& snapshot, const std::optional<SessionBackfillContext>& backfill = SessionBackfillContext{});
    void AsyncSaveMatch(MatchSaveSnapshot snapshot, std::optional<SessionBackfillContext> backfill = SessionBackfillContext{});
    int UnsavedMatchCount() const noexcept {
        return m_unsavedMatchCount.load(std::memory_order_relaxed);
    }
    void AsyncRetryUnsavedMatches();
    bool DeleteMatch(int64_t matchId, const std::string& account, std::string& error);
    bool SetMatchResult(int64_t matchId, const std::string& account, bool won, std::string& error,
                        std::function<void()> committed = {});
    void AsyncBackUpIfDue();
    // Runs on the database queue after any match saves already queued.
    void AsyncAfterQueuedSaves(std::function<void()> job);
    bool ApplyRatingSpan(std::span<const MatchRatingWrite> span);
    void AsyncApplyRatingSpan(std::vector<MatchRatingWrite> span);
    std::vector<RestorableRatingMatch> LoadOpenRatingWork();
    std::vector<TrackedAccounts::RankObservation> LoadRatingObservations(
        const std::string& primaryId, const std::string& playlistKey, int64_t sinceUnix);
    bool HasRankHistoryEstimates(const std::string& primaryId);
    std::vector<MatchRatingWrite> RecoverRankHistory(
        const std::string& primaryId, const TrackedAccounts::RankHistoryByPlaylist& history);

    int64_t SaveSession(const SessionRecap& recap, const SessionBackfillContext& backfill = {});
    void AsyncSaveSession(SessionRecap recap, SessionBackfillContext backfill, std::vector<SessionRecap> others = {});
    bool UpdateSession(const SessionRecap& recap, const SessionBackfillContext& backfill = {});
    void AsyncUpdateSession(SessionRecap recap, SessionBackfillContext backfill);
    int BackfillSessions(const SessionBackfillContext& context, int chunkSize = 500);
    std::vector<SessionRecap> ListSessions(const std::string& account, int offset = 0, int limit = 50);
    SessionRecap GetSession(int64_t id);

    void AcceptHistoryEffects(const database::HistoryOverlayInput& input);
    database::ReadSnapshot<std::vector<SessionMatchSummary>> RecentHistory(RecentMatchesKey::View key);
    auto& RecentMatchesModel() {
        return m_recentMatches;
    }
    database::ReadSnapshot<LifetimeMmrSeries> LifetimeHistory(LifetimeMmrKey::View key);
    auto& StreamingRecentMatchesModel() {
        return m_streamingRecentMatches;
    }
    auto& LifetimeMmrModel() {
        return m_lifetimeMmr;
    }
    auto& TournamentBracketModel() {
        return m_tournamentBracket;
    }
    std::optional<PersonRecord> GetPlayerEncounterRecord(const std::string& account, const std::string& primaryId);
    void AsyncGetPlayerEncounterRecord(std::string account, std::string primaryId,
                                       std::function<void(const std::string&, const std::string&, const PersonRecord&)> complete);
    void GetPeopleRecords(const std::string& primaryId, std::vector<PersonRecord>& outPeople);
    auto& InsightsModel() {
        return m_insights;
    }
    auto& RecapMatchesModel() {
        return m_recapMatches;
    }
    void GetGamemodeStats(const std::string& primaryId, const std::string& gamemode, int& wins, int& losses, int& gamesPlayed);
    void GetStreakStats(const std::string& primaryId, int& outCurWin, int& outCurLoss, int& outLongestWin, int& outLongestLoss);
    auto& AccountStatsModel() {
        return m_accountStats;
    }
    auto& DetailedStatsSummaryModel() {
        return m_detailedStatsSummary;
    }

    bool ExportLocalData(LocalDataExport scope, std::string& exportPath, std::string& error);
    std::shared_ptr<const LocalHistoryReview> ReviewLocalMatchHistory(std::string& error);
    bool DeleteLocalMatchHistory(std::string& error, const LocalHistoryReview* reviewed = nullptr);
    DbMergeResult MergeDatabase(const std::string& sourceDbPath);
    // BakkesMod DejaVu history is offered once per install and attributed to one local account.
    int CountDejaVuOffer(const std::filesystem::path& playerCounterPath);
    // Names come from match history, so only local accounts that have played on this PC are offered.
    void AsyncOfferDejaVuImport(std::filesystem::path playerCounterPath, std::vector<std::string> localAccounts);
    bool HasDejaVuOffer(bool allowUnnamedAccount) const;
    std::optional<DejaVuOffer> TakeDejaVuOffer(bool allowUnnamedAccount);
    DejaVuImportResult ImportDejaVuHistory(const std::filesystem::path& playerCounterPath, const std::string& account);
    bool DeclineDejaVuImport(std::string& error);
    void AsyncDeclineDejaVuImport();

    std::vector<PlayerStatRow> GetPlayerStatSeries(const std::string& primaryId,
                                                   const std::string& playlistFilter = "",
                                                   int limit = 100);
    DetailedStatsSummary GetDetailedStatsSummary();
    int GetSchemaVersion();
    void QueryMatches(const MatchQuery& query, std::vector<MatchRow>& outRows, int& outTotalCount);
    bool GetMatchDetail(int64_t matchId, MatchDetail& outDetail, const std::string& accountPrimaryId);
    bool GetMatchDetailByGuid(const std::string& matchGuid, MatchDetail& outDetail, const std::string& accountPrimaryId);
    auto& MatchPageModel() {
        return m_matchPage;
    }
    auto& MatchDetailModel() {
        return m_matchDetail;
    }

    // Zero means no players matched; a failed write leaves the replay eligible for retry.
    std::optional<int> ApplyReplayBoost(const ReplayBoostReport& report);
    std::vector<ReplayAnalysisTarget> ListReplaysNeedingAnalysis(int version, int limit, int64_t beforeId = 0);
    bool MarkReplayAnalyzed(int64_t id, int version, const std::string& matchGuid);
    bool HasMatchAnalytics(const std::string& matchGuid);
    bool RecordDiscoveredReplay(const std::string& filePath, const std::string& fileName, const std::string& matchGuid = "",
                                const std::string& initialState = "pending", const std::string& error = "",
                                const std::string& destinationFingerprint = "", const std::string& visibility = "");
    bool UpdateReplayUploadState(int64_t id, const std::string& state, int attempts, int64_t nextAttemptAt, int lastHttpStatus,
                                 const std::string& lastError, const std::string& ballchasingId = "", const std::string& ballchasingUrl = "",
                                 const std::string& cooldownReason = "");
    bool SetReplayUploading(const ReplayUploadRecord& record);
    bool PauseReplayUploadsForReview(const std::string& destinationFingerprint, const std::string& visibility);
    // Empty destination discards this queue entry, not the replay on disk.
    bool ResolveReplayReview(int64_t id, const std::string& destinationFingerprint);
    bool RecoverStuckUploadingReplays();
    std::vector<ReplayUploadRecord> GetPendingReplayUploads(int limit = 10);
    std::optional<ReplayUploadRecord> GetReplayUploadByPath(const std::string& filePath);
    ReplayUploadStatus GetReplayUploadStatus(const std::string& destinationFingerprint = "");
    void AsyncRetryFailedReplayUploads();
    uint64_t ReplayQueueRevision() const {
        return m_replayQueueRevision.load(std::memory_order_acquire);
    }
    std::optional<ReplayMatchInfo> QueryMatchReplayInfo(const std::string& matchGuid);
    bool SetReplayMatchGuid(int64_t id, const std::string& matchGuid);

    TrackedAccountInsertResult RegisterTrackedAccount(const TrackedAccounts::AccountRecord& record);
    std::vector<TrackedAccounts::AccountRecord> ListTrackedAccounts();
    std::optional<TrackedAccounts::AccountRecord> GetTrackedAccount(const std::string& primaryId);
    bool UpdateTrackedAccountNickname(const std::string& primaryId, const std::string& nickname);
    bool UpdateTrackedAccountLastSeen(const std::string& primaryId, const std::string& lastKnownName, int64_t seenAtUnix);
    bool UpdateTrackedAccountRefreshAttempt(const std::string& primaryId, int64_t attemptedAtUnix);
    bool UpdateTrackedAccountLastKnownName(const std::string& primaryId, const std::string& lastKnownName);
    std::optional<std::string> FindLatestPlayerName(const std::string& primaryId);
    bool SaveTrackedAccountRanks(const std::string& primaryId,
                                 const std::vector<TrackedAccounts::PlaylistRank>& ranks,
                                 int64_t fetchedAtUnix);
    std::map<std::string, TrackedAccounts::PlaylistRank> GetTrackedAccountRanks(const std::string& primaryId);
    std::vector<TrackedAccounts::RankHistorySeries> GetTrackedAccountRankHistory(
        const std::vector<std::string>& primaryIds, const std::string& playlistKey, int64_t sinceUnix = 0);
    bool DeleteTrackedAccount(const std::string& primaryId);
    int ImportTrackedAccounts(const std::vector<TrackedAccounts::AccountRecord>& records);

    bool UpsertSeasons(const std::vector<SeasonRecord>& seasons);
    std::vector<SeasonRecord> GetSeasons();
    std::optional<OmniStats::SeasonWrapped::Payload> GetSeasonWrappedPayload(const std::string& primaryId, const SeasonSummary& summary);
    bool ObserveRankedSeason(const std::string& primaryId, const std::string& playlistKey, int matchesPlayed, int64_t observedAt);
    bool SaveTrackedAccountRewards(const std::string& primaryId, int season, int level, int wins, int64_t observedAt);
    std::optional<TrackedAccountReward> GetTrackedAccountRewards(const std::string& primaryId, int season);
    auto& SeasonSummariesModel() {
        return m_seasonSummaries;
    }

    std::optional<std::vector<PlayerNotes::Note>> ListPlayerNotes();
    std::optional<std::vector<PlayerNotes::Tag>> ListPlayerTags();
    std::optional<std::vector<std::string>> GetPlayerTags(const PlayerNotes::Identity& identity);
    bool SetPlayerTag(const PlayerNotes::Identity& identity, std::string_view tag, bool add,
                      int64_t nowUnix, std::string* error = nullptr);
    void AsyncSetPlayerTag(PlayerNotes::Identity identity, std::string tag, bool add, uint64_t requestId);
    std::optional<PlayerScoutProfile> GetPlayerScoutProfile(const std::string& account, const std::string& playerId);
    auto& PlayerScoutModel() {
        return m_playerScout;
    }
    std::optional<PlayerNotes::Note> GetPlayerNote(const PlayerNotes::Identity& identity);
    bool SavePlayerNote(const PlayerNotes::Identity& identity, std::string_view text, std::string_view lastKnownName,
                        int64_t nowUnix, std::string* error = nullptr);
    bool DeletePlayerNote(const PlayerNotes::Identity& identity, std::string* error = nullptr);
    void AsyncLoadPlayerNotes();
    std::shared_ptr<const stores::PlayerNotesSnapshot> GetPlayerNotesSnapshot() const {
        return m_playerNotes.GetSnapshot();
    }
    void AsyncSavePlayerNote(PlayerNotes::Identity identity, std::string text, std::string lastKnownName, uint64_t requestId);
    void AsyncDeletePlayerNote(PlayerNotes::Identity identity, uint64_t requestId);

    // Settings
    [[nodiscard]] bool SetSetting(const std::string& key, const std::string& value);
    void AsyncSetSetting(std::string key, std::string value);
    std::string GetSetting(const std::string& key, const std::string& defaultValue = "");

    sqlite3* GetRawDb() {
        return m_db.Handle();
    }
    std::string GetDatabasePath() const {
        return m_dbPath;
    }

  private:
    friend class ProInputs;
    class ReadLease {
      public:
        ReadLease(database::ReaderPool::Lease lease, std::unique_lock<std::mutex> lock,
                  database::sqlite::Connection& writer)
            : m_lease(std::move(lease)), m_lock(std::move(lock)), m_writer(writer) {}
        database::sqlite::Connection& Get() {
            return m_lease.IsValid() ? m_lease.Get() : m_writer;
        }

      private:
        database::ReaderPool::Lease m_lease;
        std::unique_lock<std::mutex> m_lock;
        database::sqlite::Connection& m_writer;
    };

    ReadLease ReadConnection() {
        database::RenderThreadGuard::Check();
        const bool hasPool = m_readerPool.HasPool();
        auto lease = hasPool ? m_readerPool.Acquire() : database::ReaderPool::Lease{};
        std::unique_lock lock(m_writeMutex, std::defer_lock);
        if (!lease.IsValid()) lock.lock();
        return ReadLease(std::move(lease), std::move(lock), m_db);
    }
    std::unique_lock<std::mutex> LockWriter() {
        database::RenderThreadGuard::Check();
        return std::unique_lock<std::mutex>(m_writeMutex);
    }

    using DbJobPriority = database::DatabaseJobQueue::Priority;

    bool PersistSession(const SessionRecap& recap, const SessionBackfillContext* backfill, bool update,
                        bool journaled, int64_t* insertedId = nullptr);
    void SubmitSession(SessionRecap& recap, SessionBackfillContext* backfill, bool update);
    bool DeleteHistoryOnWriter(std::string& error, const LocalHistoryReview* reviewed);
    bool DeleteMatchOnWriter(int64_t matchId, const std::string& account, std::string& error);
    using WriteStatus = database::repository::MatchRepository::WriteStatus;
    using SaveOutcome = database::repository::MatchRepository::SaveOutcome;
    enum class MatchWriteResult { Applied,
                                  Ignored,
                                  Deferred };

    TelemetryManager::MatchAttribution CaptureMatchAttribution() const;
    SaveOutcome SaveMatchOnWriter(const MatchSaveSnapshot& snapshot, const std::optional<SessionBackfillContext>& backfill,
                                  TelemetryManager::MatchAttribution& attribution, WriteStatus& status);
    bool SetMatchResultOnWriter(int64_t matchId, const std::string& account, bool won, WriteStatus& status);
    bool ApplyRatingSpanOnWriter(std::span<const MatchRatingWrite> span, WriteStatus& status);
    MatchWriteResult TryMatchWrite(database::PendingMatchWrite& write);
    void DeferMatchWrite(database::PendingMatchWrite&& write);
    void JournalUnsavedMatches();
    bool RunOnWriter(const std::function<bool()>& write, std::string& error);
    void RetryUnsavedMatches();
    void InvalidateMatchHistory();
    void MarkRecordedMatchOnWriter(int64_t matchId);
    void InvalidateHistoryStats();
    void InvalidateSessionInsights(const SessionRecap& recap);

    database::sqlite::Connection m_db; // writer connection
    database::ReaderPool m_readerPool; // 2-4 read-only connections
    std::string m_dbPath;
    std::string m_initializationError;
    bool m_requiresNewerVersion = false;
    std::mutex m_writeMutex;
    std::atomic<int64_t> m_firstRecordedMatchId{0};
    std::atomic<uint64_t> m_replayQueueRevision{0};
    // touched only by the job queue
    std::deque<database::PendingMatchWrite> m_unsavedMatches;
    std::chrono::seconds m_matchRetryDelay{1};
    std::atomic<int> m_unsavedMatchCount{0};

    database::AcceptedHistoryOverlay m_historyOverlay;

    std::map<std::pair<std::string, uint64_t>, std::pair<int64_t, int64_t>> m_sessionIdByGeneration;
    mutable std::mutex m_dejaVuMutex;
    std::optional<DejaVuOffer> m_dejaVuOffer;
    stores::PlayerNotesStore m_playerNotes;

    std::atomic<std::shared_ptr<TelemetryManager>> m_telemetry;
    std::vector<TelemetryManager::MatchAttribution> m_recoveredMatches;
    bool m_recoveredFirstResult = false;
    std::shared_ptr<SummaryService> m_summaries;
    database::DatabaseJobQueue m_jobQueue;
    database::ReadModel<AccountStatsKey, AccountStats> m_accountStats;
    database::ReadModel<DetailedStatsSummaryKey, DetailedStatsSummary> m_detailedStatsSummary;
    database::ReadModel<TournamentBracketKey, Tournaments::BracketResult> m_tournamentBracket;
    database::ReadModel<SeasonSummariesKey, std::vector<SeasonSummary>> m_seasonSummaries;
    database::ReadModel<InsightsKey, InsightsHistory> m_insights;
    database::ReadModel<RecapMatchesKey, std::vector<MatchRow>> m_recapMatches;
    database::ReadModel<MatchPageKey, MatchPage> m_matchPage;
    database::ReadModel<MatchDetailKey, MatchDetail> m_matchDetail;
    database::ReadModel<RecentMatchesKey, std::vector<SessionMatchSummary>> m_recentMatches;
    database::ReadModel<RecentMatchesKey, std::vector<SessionMatchSummary>> m_streamingRecentMatches;
    database::ReadModel<LifetimeMmrKey, LifetimeMmrSeries> m_lifetimeMmr;
    database::ReadModel<PlayerScoutKey, std::optional<PlayerScoutProfile>> m_playerScout;
};
