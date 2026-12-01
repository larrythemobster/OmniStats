#pragma once
#include "core/state/MatchEvent.hpp"
#include <string>
#include <unordered_map>
#include <mutex>
#include <shared_mutex>
#include <atomic>
#include <vector>
#include <map>
#include <array>
#include <memory>
#include <cstdint>
#include <cstddef>
#include <optional>
#include "core/game/Insights.hpp"
#include "core/game/MatchAnalytics.hpp"
#include "core/accounts/PlayerNotes.hpp"
#include "core/accounts/PlayerScout.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "core/state/SessionTypes.hpp"
#include "database/DatabaseTypes.hpp"

#include "core/state/MatchTypes.hpp"
#include "core/state/StoreSnapshots.hpp"
#include "core/state/store/HistoryStore.hpp"
#include "core/state/store/InsightsStore.hpp"
#include "core/state/store/HistoryViewStore.hpp"
#include "core/state/store/PlayerNotesStore.hpp"
#include "core/state/store/PlayerScoutStore.hpp"

using InsightsState = stores::InsightsStore;
using HistoryViewState = stores::HistoryViewStore;

struct ConfigData;

// Decomposed state sections
struct UIState {
    // Visibility & UI Flags controlled by InputManager/Overlay Settings
    std::atomic<bool> showOverlay{false}; // Triggered by Tab/LB
    std::atomic<bool> showMenu{false};    // Triggered by F5
    std::atomic<bool> mmrEnabled{true};
    std::atomic<MmrCategory> rosterMmrCategory{MmrCategory::Best};
    std::atomic<MmrCategory> graphMmrCategory{MmrCategory::TwoVTwo};
    std::atomic<uint64_t> graphManualMatchGeneration{UINT64_MAX};
    std::atomic<MmrCategory> rankProgressMmrCategory{MmrCategory::TwoVTwo};

    // F7 while F8 is active toggles the lifetime MMR graph. It always shows the
    // latest 25 matches, preserving per-match dots at the overlay's card width.
    std::atomic<bool> h2hExpanded{false};     // F7: Show live match stats
    std::atomic<bool> showSessionView{false}; // F8: Show session stats/graph instead of H2H
    std::atomic<bool> showGraphView{false};
    std::atomic<int> graphOffset{0};

    // Auto match summary popup
    std::atomic<bool> showMatchSummary{false};
    std::atomic<int64_t> matchSummaryStartMs{0};
    // Set when a finished session was captured into lastSessionRecap.
    std::atomic<bool> showSessionRecap{false};

    // Steady-clock millisecond timestamps for event-driven overlay visibility.
    std::atomic<int64_t> lastMatchStartMs{0};
    std::atomic<int64_t> firstCountdownOfMatchMs{0};
    std::atomic<int64_t> lastCountdownMs{0};
    std::atomic<int64_t> lastGoalMs{0};
    std::atomic<int64_t> lastMatchEndMs{0};
    std::atomic<int64_t> lastPodiumMs{0};
    std::atomic<bool> inGoalReplay{false};

    // Initial applies the pinned rank-progress playlist; later revisions only drop hidden extra playlists.
    void ApplyRankProgressConfig(const ConfigData& config, bool initial);

    // Dashboard layout edit mode
    std::atomic<bool> dashboardLayoutEditMode{false};

    // Caching layer for Database Stats
    mutable std::mutex dbStatsMutex;
    CachedDbStats cachedDbStats;
    uint64_t dbStatsRequestId = 0;
    std::string dbStatsAccount;
    uint64_t RequestDbStats(const std::string& account);
    std::optional<uint64_t> DbStatsRefreshRequest(const std::string& account);
    void PublishDbStats(uint64_t requestId, CachedDbStats stats);
    void InvalidateDbStats();

    std::atomic<bool> dbStatsDirty{true};
    std::atomic<uint64_t> dbStatsVersion{1};

    // Input debug/capture state (written by InputManager, read by the UI controller)
    std::atomic<int> lastKeyboardKeyPressed{-1};
    std::atomic<int> lastControllerButtonPressed{-1};
    std::atomic<int> lastRawControllerButtonPressed{-1};
    std::atomic<bool> inputCaptureActive{false};
    std::atomic<bool> controllerIsGameController{false};
    std::atomic<bool> controllerConnected{false};
    // Protected by a simple mutex since std::string isn't atomic
    mutable std::mutex controllerDebugMutex;
    std::string controllerDebugName;

    // Background update discovery status. Checks run at startup, periodically,
    // and when Settings is opened; installing an update remains user-controlled
    // while the app is already running.
    std::atomic<bool> updateChecked{false};
    std::atomic<bool> updateAvailable{false};
    std::atomic<bool> updateDownloading{false};
    std::atomic<bool> updateDownloadFailed{false};
    std::atomic<bool> updatePromptShown{false};
    std::atomic<bool> appExitRequested{false};
    std::atomic<bool> databaseUpgradeIncomplete{false};
    mutable std::mutex updateMutex;
    std::string updateAvailableVersion;

    // DejaVu history waiting for its one-time import prompt; players > 0 while pending.
    mutable std::mutex dejaVuMutex;
    std::string dejaVuPath;
    // Local accounts with recorded matches, as {primary id, latest name}.
    std::vector<std::pair<std::string, std::string>> dejaVuAccounts;
    std::atomic<int> dejaVuPlayers{0};

    // Stats API config verification state (set on startup or settings check)
    mutable std::mutex statsApiMutex;
    StatsApiConfig::CheckResult statsApiResult;
    std::atomic<bool> statsApiChecked{false};
    // True while OmniStats holds an open connection to Rocket League's Stats API socket.
    std::atomic<bool> statsApiConnected{false};
    std::atomic<bool> ballchasingTokenRejected{false};
    mutable std::mutex replayUploadMutex;
    ReplayUploadStatus replayUploadStatus;
    std::string lastBallchasingMatchGuid;
    std::string lastBallchasingUrl;
    std::atomic<uint64_t> replayUploadVersion{0};
};

using HistoryState = stores::HistoryStore;
using PlayerNotesState = stores::PlayerNotesStore;
using PlayerScoutState = stores::PlayerScoutStore;

class LiveMatchStore;

class SessionState : public std::enable_shared_from_this<SessionState> {
  public:
    UIState ui;
    SessionState();
    ~SessionState();

    std::shared_ptr<LiveMatchStore> liveMatch;
    HistoryState history;
    InsightsState insights;
    HistoryViewState historyView;
    PlayerNotesState notes;
    PlayerScoutState scout;
    std::atomic<std::shared_ptr<const SeasonSummarySnapshot>> seasonSummaries;

    void SelectGraphPlaylist(MmrCategory category);
    void ResumeGraphFollow();
    void clearActiveMatchOnDisconnect();

    // Returns whether a recap was captured.
    bool startNewSessionLocked(int64_t endedAtUnix, stores::HistoryData& data);
    void syncSessionMmrChangeLocked(stores::HistoryData& data);
    void selectMmrOwnerLocked(const std::string& primaryId, stores::HistoryData& data);
};
