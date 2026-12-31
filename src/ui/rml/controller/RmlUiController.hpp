#pragma once
#include "ui/rml/controller/ModalDocument.hpp"
#include "ui/rml/controller/AccountsMotion.hpp"
#include "ui/rml/controller/DashboardMotion.hpp"
#include "ui/rml/controller/DepartureMotion.hpp"
#include "ui/rml/controller/Flourish.hpp"
#include "ui/rml/controller/InsightsMotion.hpp"
#include "ui/rml/controller/NumberMotion.hpp"
#include "ui/rml/controller/RecapMotion.hpp"
#include "ui/rml/settings/ControlMotion.hpp"
#include "ui/rml/settings/LayoutMotion.hpp"

#include <RmlUi/Core/EventListener.h>
#include <array>
#include <RmlUi/Core/Types.h>
#include <windows.h>
#include <d3d11.h>
#include <atomic>
#include <cstdint>
#include <chrono>
#include <functional>
#include <future>
#include <map>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

class AccountClient;

#include "core/config/Config.hpp"
#include "core/tournaments/TournamentSchedule.hpp"
#include "ui/UiState.hpp"
#include "ui/WhatsNew.hpp"
#include "database/HistoryReadTypes.hpp"
#include "ui/rml/backend/RmlFileInterface.hpp"
#include "ui/rml/backend/RmlRenderInterfaceD3D11.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/rml/controller/RmlLiveModel.hpp"
#include "ui/rml/views/InsightsView.hpp"
#include "ui/rml/views/HistoryView.hpp"
#include "ui/rml/views/OnboardingView.hpp"
#include "ui/rml/views/AccountsView.hpp"
#include "ui/rml/views/PlayerNoteView.hpp"
#include "ui/rml/views/PlayerProfileView.hpp"
#include "ui/rml/views/PollView.hpp"
#include "ui/rml/backend/RmlSystemInterfaceWin32.hpp"
#include "ui/rml/controller/RmlRenderSnapshot.hpp"
#include "ui/rml/services/BackgroundTaskService.hpp"
#include "ui/rml/services/InputCaptureService.hpp"
#include "ui/rml/settings/SettingsPages.hpp"
#include "ui/rml/services/FontService.hpp"

class DatabaseManager;
class RemoteConfig;
class TelemetryManager;
struct DbMergeResult;
struct LocalHistoryReview;
class AccountManagerService;
namespace Rml {
    class Context;
    class Element;
    class ElementDocument;
    class ElementInstancer;
    class Event;
    class StyleSheetContainer;
}

class RmlUiController final : public Rml::EventListener {
    friend class RmlUiControllerStateTest;
    friend class AccountsViewTest;

  public:
    RmlUiController(std::shared_ptr<UiState> state,
                    std::shared_ptr<DatabaseManager> dbManager,
                    std::shared_ptr<AccountManagerService> accounts = nullptr,
                    std::shared_ptr<RemoteConfig> remoteConfig = nullptr,
                    std::shared_ptr<Tournaments::TournamentScheduleService> tournamentService = nullptr,
                    std::shared_ptr<TelemetryManager> telemetry = nullptr,
                    std::shared_ptr<AccountClient> accountClient = nullptr);
    ~RmlUiController() override;

    bool Initialize(HWND hwnd, ID3D11Device* device, ID3D11DeviceContext* context, int width, int height, float dpiScale);
    void Shutdown();
    void ShutdownBackgroundTasks();
    void RecheckInterruptedSetup();
    void Resize(int width, int height, float dpiScale);
    void SetDpiScale(float dpiScale);
    bool ProcessWindowMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    bool ApplyMouseCursor();
    void Update(const ConfigData& config, bool configChanged = true, uint64_t configRevision = 0);
    void Render();
    bool ShouldRender() const;
    void RequestRender();
    bool IsDashboardCaption(int x, int y) const;
    bool HasPendingInteractionUpdate() const noexcept {
        return m_interactionUpdatePending;
    }
    std::optional<int64_t> NextVisibilityWakeMs() const noexcept {
        return m_nextVisibilityWakeMs;
    }
    bool HasExplicitUi() const;
    bool WantsInteraction() const;
    bool WantsAttention() const;
    void OpenSettings();
    bool IsOnboardingVisible() const noexcept {
        return m_onboarding.IsVisible();
    }
    void OpenInsights();
    void OpenHistory();
    void OpenAccounts();

    void ProcessEvent(Rml::Event& event) override;
    static const char* DemoKdClass(int demos, int demoed);
    static std::string FormatDemoKd(int demos, int demoed);
    static std::string RenderWhatsNew(const std::vector<WhatsNew::Change>& changes, std::string_view version, bool morePage);

  private:
    enum class SettingsPage {
        Display,
        Reminders,
        Appearance,
        Controls,
        Accounts,
        DataSupport,
        Cards,
        Statistics,
        Ranks,
        Replays,
        Troubleshooting,
        Formatting,
        Streaming,
        More,
        Count
    };

    using BindCaptureTarget = ::BindCaptureTarget;

    enum class DragKind { None,
                          LayoutPreview,
                          DashboardWidget,
                          DashboardGraphResize,
                          OverlayMove,
                          OverlayResize,
                          OverlayWidget,
                          OverlayToolboxWidget,
                          SettingsMove,
                          FloatingCard,
                          ColorField,
                          ColorHue };

    struct DragSnapRect {
        float x = 0.0f;
        float y = 0.0f;
        float w = 0.0f;
        float h = 0.0f;
    };

    struct FloatingDragPositions {
        float sessionX = 0.0f;
        float sessionY = 0.0f;
        float summaryX = 0.0f;
        float summaryY = 0.0f;
    };

    struct DragState {
        DragKind kind = DragKind::None;
        DashboardLayout::WidgetId widget = DashboardLayout::WidgetId::LiveRoster;
        std::string containerId;
        std::string sourceContainerId;
        float startMouseX = 0.0f;
        float startMouseY = 0.0f;
        float startX = 0.0f;
        float startY = 0.0f;
        float startW = 0.0f;
        float startH = 0.0f;
        DragSnapRect geometry;
        FloatingDragPositions floatingPositions;
        bool allowDock = false;
        Rml::Element* element = nullptr;
        Rml::Element* guideX = nullptr;
        Rml::Element* guideY = nullptr;
        Rml::Element* dropTarget = nullptr;
        bool dropAfter = false;
        Rml::Element* previewMap = nullptr;
        Rml::Element* dragLabel = nullptr;
        DragSnapRect previewCanvas;
        Rml::Element* dockGuide = nullptr;
        Rml::Element* dockTarget = nullptr;
        struct OverlayTarget : DragSnapRect {
            Rml::Element* card;
        };
        std::vector<OverlayTarget> snapRects;
        bool moved = false;
    };

    class LayoutDrag {
      public:
        explicit LayoutDrag(RmlUiController& owner) : m_owner(owner) {}
        void HandleMouseDown(Rml::Element* target, Rml::Event& event);
        void HandleMouseMove(Rml::Event& event);
        void HandleMouseUp(Rml::Event& event);
        void CancelPreviewDrag();
        void Cancel();
        DragState m_drag;
        bool m_suppressPreviewClick = false;

      private:
        void BeginPreviewDrag(Rml::Element* block, Rml::Event& event);
        void UpdatePreviewDrag(Rml::Event& event);
        void SetPreviewPosition(float x, float y);
        void SetPreviewDrop(Rml::Element* target, bool after = false);
        void FinishPreviewDrag(bool commit);
        void FollowPointer(float x, float y);
        void ClearDashboardFeedback();
        void CollectOverlayTargets(Rml::Element* source);
        const DragState::OverlayTarget* OverlayTargetAt(float x, float y) const;
        void UpdateOverlayDockHover(float mouseX, float mouseY);
        RmlUiController& m_owner;
    };

    class ThemeEditor {
      public:
        explicit ThemeEditor(RmlUiController& owner) : m_owner(owner) {}
        void ApplyColorPick(float mouseX, float mouseY);
        void RefreshColorPickPreview(bool updateFieldGradient);
        void RefreshThemeEditorControls(std::string_view preserveHexKey = {});
        void CommitColorPick();
        ConfigData PreviewConfig() const;
        Themes::Palette& EnsureDraft();
        ColorRGBA* Color(std::string_view key);
        bool HandleAction(std::string_view action, Rml::Element* target);
        void HandleInput(std::string_view key, const std::string& value);
        void Revert();
        void RefreshStatus();
        bool Pending() const;
        std::optional<Themes::Palette> m_draft;
        std::optional<Themes::Palette> m_resetUndo;
        std::set<std::string> m_openGroups;
        std::map<std::string, std::string> m_invalidColors;
        std::string m_nameDraft;
        std::string m_importDraft;
        std::string m_message;
        std::optional<size_t> m_deleteTheme;
        bool m_messageError = false;
        std::string m_editColorKey;
        float m_editColorHue = 0.0f;
        bool m_colorPickDirty = false;
        int m_colorPickerGradientHue = -1;

      private:
        RmlUiController& m_owner;
    };

    void SnapshotState();
    const std::string& EffectivePrimaryId() const {
        return m_snap.myPrimaryId.empty() ? m_config.last_primary_id : m_snap.myPrimaryId;
    }
    void UpdateInputCapture();
    void UpdateThemeProperties();
    void CaptureBaseStyleSheet();
    void ReloadUiResources();
    void RebuildVisibleUi(bool force = false, bool configChanged = false, std::optional<DashboardLayout::WidgetId> moved = {});
    void UpdateMotionPreference();
    void RefreshLiveUi(bool allowStructural, bool rebuiltMainStructure = false);
    float DashboardGraphScale() const;
    void RefreshMmrGraph();
    void ReplayPointerAfterLayout();
    void SetElementRml(Rml::Element* element, const std::string& rml, bool replayPointer = false);
    void SetElementText(Rml::Element* element, const std::string& text);
    void RebuildOverlay();
    void RefreshSessionView();
    void RebuildDashboard();
    void ToggleDashboardWidget(DashboardLayout::WidgetId widget);
    void RepositionDashboardWidget(DashboardLayout::WidgetId widget);
    void RefreshLayoutPreview(DashboardLayout::WidgetId moved);
    uint64_t SettingsHash(bool refreshRoster);
    void RebuildSettings(std::optional<uint64_t> settingsHash = {});
    void RebuildToast();
    bool FitPreviousGames();
    bool FitOverlayCards();

    std::string RenderWidget(DashboardLayout::WidgetId id, bool dashboard);
    std::string RenderDashboardControls(DashboardLayout::WidgetId id) const;
    std::string RenderLiveMatchStats();
    std::string RenderSessionStats(bool compact = false, bool includeStreak = true);
    enum class GraphSurface { Dashboard,
                              Overlay,
                              Floating };
    std::string RenderMmrGraph(GraphSurface surface);
    std::string RenderGraphPanControls() const;

    std::string RenderDemoTracker();
    void OpenStatsApiFixIfNeeded();
    void SyncPromptVisibility();
    void RebuildPromptRoot();
    void SetPromptRml(const std::string& rml);
    enum class StatsApiPrompt { Hidden,
                                Asking,
                                Repairing,
                                Repaired,
                                Failed,
                                NotFound };
    void SetStatsApiPrompt(StatsApiPrompt state);
    bool DejaVuPromptReady() const;
    void CheckDejaVuPrompt();
    std::string RenderDejaVuPrompt() const;
    void CheckSharePrompt();
    void AnswerSharePrompt(bool share);
    void CheckPollPrompt();
    bool HandlePollAction(const std::string& action, Rml::Element* target);
    std::string RenderMatchSummary();
    int64_t MatchSummaryEndMs(int64_t nowMs);
    void RefreshMatchSummary();
    Flourish::Kind TakeFlourish();
    void ObserveDashboardMatchEnd(bool recent);
    void ClickLogo();
    bool PlayFlourish(double elapsed);
    bool PlaySessionChanges();
    std::string RenderSessionView();
    bool OverlayWidgetEnabled(DashboardLayout::WidgetId widget) const;
    bool UpdateOverlayCard(OverlayCardView& card, const OverlayLayout::ContainerConfig& container,
                           const OverlayLayout::VisibilityState& visibility, int64_t nowMs, bool force);
    void RefreshOverlayCards(const OverlayLayout::VisibilityState& visibility, int64_t nowMs, bool force);
    std::string RenderOverlayContainer(const OverlayLayout::ContainerConfig& container, bool editMode,
                                       size_t index, const OverlayCardView& card);
    // Overlay key hints (cycle / expand / session) that close the roster block.
    std::string RenderRosterFooter() const;
    std::string RenderOverlayToolbox(bool editMode);

    std::vector<RmlUiDetail::SelectOption> IdentityOptions() const;
    void SelectIdentity(const std::string& primaryId);

    void HandleClick(Rml::Element* target);
    void ReviewReplayUpload(Rml::Element* target, bool discard);
    void SetCardEnabled(DashboardLayout::WidgetId widget, bool enabled);
    void HandleChange(Rml::Element* target, Rml::Event& event);
    void HandleInput(Rml::Element* target);
    LayoutDrag m_layoutDrag{*this};
    ThemeEditor m_themeEditor{*this};
    void PanGraph(int direction);
    void BeginBindCapture(BindCaptureTarget target);
    void FinishBindCapture();
    void ClearBind(BindCaptureTarget target);
    void MoveDashboardWidget(DashboardLayout::WidgetId widget, DashboardLayout::Zone zone, int order = -1);
    void ReviewHistoryDeletion();
    void CancelDataReview();
    void DeleteLocalHistory();
    void SaveMatchResult();
    void FinishDatabaseMerge(const DbMergeResult& result);
    enum class StatsApiAction { Check,
                                ManualRepair,
                                Setup,
                                Automatic };
    bool CheckStatsApi(StatsApiAction action, bool showToast = true);
    void BrowseStatsApiPath();
    // Runs `work` off the render thread; the returned callback runs on the render thread during Update().
    bool StartBackgroundTask(std::string startedToast, std::function<std::function<void()>(std::stop_token)> work);
    void WatchPlay(const ProEngine::HabitMoment& moment);
    void PublishBackgroundTaskCompletion();
    enum class Toast { Success,
                       Info,
                       Error,
                       Event };
    void ShowToast(std::string message, Toast kind = Toast::Success, std::string title = {}, bool compact = false);
    void CopyText(const std::string& text, const char* success, Rml::Element* target = nullptr);
    bool ShareLink(const std::string& url);
    void DismissToast(Rml::Element* toast);
    void ShowUndoToast(std::string message, std::function<void()> undo);
    bool UndoToast(Rml::Element* button = nullptr);
    void ShowStartupNotices();
    // Clicks need focus too, so this only applies while a Tab press is handled.
    void LimitTabToFront(bool limit);
    void WatchUnsavedMatches();
    void RestoreBackup();
    void DeleteHistoryMatch();
    void CheckWhatsNew();
    void RefreshTournaments(bool force = false);
    database::ReadSnapshot<std::vector<SeasonSummary>> RefreshSeasonSummaries();
    void RefreshInsightsSeason(bool force, int64_t now);
    std::shared_ptr<const SeasonSummary> SelectedWrappedSeason();
    void CopySeasonCard();
    void ShareSeasonWrapped();
    bool RefreshHistorySeasonOptions(bool force);

    static bool ValidateStatsApiPath(std::string input, std::string& normalized, std::string& error);
    static const char* SettingsPageName(SettingsPage page);
    static const char* ZoneName(DashboardLayout::Zone zone);
    // The roster's "best" rank, or empty when the player has none.
    std::string BestRankTier(const PlayerData& player) const;

    Rml::Element* Root(const char* id) const;
    void SetRootRml(const char* id, const std::string& rml);
    std::string ControlValue(Rml::Element* target) const;
    bool EventChecked(Rml::Event& event, Rml::Element* target) const;

    // Insights and onboarding documents (RmlUiViews.cpp).
    void LoadViewDocuments();
    void CloseViewDocuments();
    std::array<ModalDocument*, 7> ModalDocuments() {
        return {&m_insights, &m_proPanel, &m_onboarding, &m_history, &m_accounts, &m_playerProfile, &m_playerNote};
    }
    enum class PanelExit { Close,
                           Switch };
    void ShowProPanel();
    void SelectProPage(const std::string& page, bool opening = false);
    void HideProPanel(PanelExit exit = PanelExit::Close);
    void ShowInsights(InsightsView::Tab tab, bool endedSession);
    void HideInsights(PanelExit exit = PanelExit::Close);
    void RefreshInsights(bool force);
    void RefreshRecapMatches();
    void RefreshPro(bool force);
    void RefreshProStatus();
    void ShowHistory(int64_t detailMatchId = 0, const std::string& detailMatchGuid = "");
    void HideHistory(PanelExit exit = PanelExit::Close);
    void RefreshHistory(bool force);
    void ShowAccounts();
    void HideAccounts();
    void RefreshAccounts(bool force);
    void RefreshAccountRow(const std::string& primaryId);
    void ShowPlayerProfile(const std::string& primaryId, const std::string& name);
    void HidePlayerProfile();
    void RefreshPlayerProfile();
    void ShowPlayerNote(const std::string& primaryId, const std::string& name, const std::string& context);
    void HidePlayerNote();
    // Closes immediately, or asks to confirm when the draft has unsaved edits.
    void RequestClosePlayerNote();
    void RefreshPlayerNote();
    void SnapshotNotes();
    void TriggerHistoryQuery(bool append, bool refreshView = false, bool animate = false);
    void ObserveHistoryPage(bool refreshView = false);
    void ObserveHistoryDetail(bool refreshView = false);
    void RefreshMatchReview();
    void OpenHistoryDetail(int64_t matchId, const std::string& matchGuid = "");
    void ExportRecapPng();
    void ShowOnboarding();
    void FinishOnboarding(bool skipped);
    void RefreshOnboarding();
    void CheckAccountLinkPrompt();
    bool HandleViewAction(const std::string& action, Rml::Element* target);
    bool HandlePlayerProfileAction(const std::string& action, Rml::Element* target);
    bool HandlePlayerNoteAction(const std::string& action, Rml::Element* target);
    bool HandleInsightsAction(const std::string& action, Rml::Element* target);
    bool HandleHistoryAction(const std::string& action, Rml::Element* target);
    bool HandleAccountsAction(const std::string& action, Rml::Element* target);
    bool HandlePromptsAction(const std::string& action, Rml::Element* target);
    bool HandleOnboardingAction(const std::string& action, Rml::Element* target);

    std::shared_ptr<UiState> m_state;
    std::shared_ptr<DatabaseManager> m_dbManager;
    std::shared_ptr<AccountManagerService> m_accountsService;
    std::shared_ptr<AccountClient> m_accountClient;
    HWND m_hwnd = nullptr;
    float m_dpiScale = 1.0f;
    // ui_scale currently pushed into the RmlUi context.
    float m_appliedUiScale = 1.0f;
    int m_width = 1;
    int m_height = 1;

    RmlFileInterface m_fileInterface;
    RmlSystemInterfaceWin32 m_systemInterface;
    RmlRenderInterfaceD3D11 m_renderInterface;
    Rml::Context* m_context = nullptr;
    Rml::ElementDocument* m_document = nullptr;
    // drawn above every other document
    Rml::ElementDocument* m_toastDocument = nullptr;
    Rml::SharedPtr<Rml::StyleSheetContainer> m_baseStyleSheet;
    std::string m_baseStyleSheetSource;
    std::string m_scaledCardStyleSheetSource;
    bool m_scaledCardFonts = false;
    bool m_appliedRaisedCards = false;
    bool m_rmlInitialized = false;
    bool m_rmlInterfacesInstalled = false;
    std::unique_ptr<Rml::ElementInstancer> m_graphLineInstancer;
    bool m_graphUpgradeLayoutDirty = false;
    ID3D11DeviceContext* m_d3dContext = nullptr;
    ModalView<InsightsView> m_insights{"res://insights.rml"};
    ModalDocument m_proPanel{"res://pro.rml"};
    InsightsView::Tab m_proReturnTab = InsightsView::Tab::Recap;
    bool m_proEntryVisible = false;
    ModalView<OnboardingView> m_onboarding{"res://onboarding.rml"};
    ModalView<HistoryView> m_history{"res://history.rml"};
    ModalView<AccountsView> m_accounts{"res://accounts.rml"};
    ModalView<PlayerProfileView> m_playerProfile{"res://player_profile.rml"};
    std::string m_chartLineColor;
    std::shared_ptr<const LiveMatchSnapshot> m_lastProfileRoster;
    uint64_t m_lastProfileVersion = 0;
    uint64_t m_lastProfileScout = 0;
    ModalView<PlayerNoteView> m_playerNote{"res://player_note.rml"};
    uint64_t m_nextPlayerNoteRequestId = 0;
    uint64_t m_nextPlayerTagRequestId = 0;
    uint64_t m_lastScoutViewVersion = std::numeric_limits<uint64_t>::max();
    bool m_playerNotesRequested = false;
    uint64_t m_lastViewNotesVersion = std::numeric_limits<uint64_t>::max();
    uint64_t m_lastAccountsVersion = std::numeric_limits<uint64_t>::max();
    std::chrono::steady_clock::time_point m_lastAccountsRelativeRender{};
    std::string m_lastAccountsActive;
    static constexpr int64_t kSessionRecapIdleTimeoutMs = 5 * 60 * 1000;
    std::optional<int64_t> m_sessionRecapDismissAtMs;
    uint64_t m_lastRecapSequence = 0;
    // True while the recap tab shows a session captured when it ended rather
    // than the live one.
    bool m_insightsShowsEndedSession = false;
    std::string m_insightsAccount;
    uint64_t m_lastInsightsRevision = std::numeric_limits<uint64_t>::max();
    struct ProJobResult;
    void ApplyProResult(ProJobResult& result);
    void OpenProPricing();
    bool m_scrollToProTrends = false;
    bool m_scrollToChallengeError = false;
    bool m_proPricingAway = false;
    int64_t m_proPricingUntil = 0;
    std::future<std::shared_ptr<ProJobResult>> m_proJob;
    struct ProReportCache;
    std::shared_ptr<ProReportCache> m_proReports;
    std::optional<ProProgress::CoachingReport> m_proCoachToSave;
    int64_t m_proFreeRecapSession = 0;
    int64_t m_proFreeNextAt = 0;
    bool m_proHistoryLoading = false;
    void RecordShownCoaching();
    ProReportScope m_proKey;
    std::string m_proMapsKey;
    struct ProSetupResult;
    void RefreshProSetup(const EntitlementSnapshot& entitlement, bool force);
    std::future<std::shared_ptr<ProSetupResult>> m_proSetupJob;
    std::string m_proSetupKey;
    ReplayCoverage m_replayCoverage;
    ProReplayHabitsView::ReplayFiles m_habitFiles;
    ProEngine::RoadmapReport m_proRoadmap;
    uint64_t m_proTargetRevision = 0;
    // Runs on the next Pro job, off the UI thread.
    struct ProChallengeCommand {
        std::string finding;
        int playlistId = -1, games = 0;
        bool cancel = false;
    };
    std::optional<ProChallengeCommand> m_proChallengeCommand;
    struct ProRankGoalCommand {
        int playlistId, tier;
    };
    std::optional<ProRankGoalCommand> m_proRankGoal;
    int m_proChallengeRevision = 0;
    void RefreshChallengeNote();
    void RefreshReplaySaveNote();
    int m_replaySaveNotedKey = 0;
    std::optional<uint64_t> m_challengeNoteSequence;
    std::future<std::string> m_challengeNote;
    int64_t m_proStatusChecked = -1;
    int64_t m_proCompareAtMs = 0;
    void RefreshComparison(const EntitlementSnapshot& entitlement);
    int m_proStatusState = -1;
    uint64_t m_lastRecapGameVersion = std::numeric_limits<uint64_t>::max();
    MatchPageKey m_historyPageKey;
    MatchDetailKey m_historyDetailKey;
    uint64_t m_lastHistoryPageRevision = 0;
    uint64_t m_lastHistoryDetailRevision = 0;
    struct ReviewJobResult {
        std::shared_ptr<const MatchDetail> detail;
        std::string account;
        int64_t checkedAtUnix = 0;
        ProEngine::MatchReview report;
        std::wstring replay;
        bool replayLookupFailed = false;
    };
    std::future<ReviewJobResult> m_reviewJob;
    bool m_historyDeleteInProgress = false;
    std::string m_lastOnboardingIdentityRml;
    bool m_recapCapturePending = false;

    ConfigData m_config;
    RmlRenderSnapshot m_snap;
    uint64_t m_lastGameVersion = 0;
    uint64_t m_lastSummarySequence = 0;
    uint64_t m_lastHideOverlaySequence = 0;
    bool m_showMatchSummary = false;
    uint64_t m_arrivedSummarySequence = 0;
    // 0 when the summary slot is empty
    uint64_t m_summaryKey = 0;
    uint64_t m_lastHistoryVersion = 0;
    uint64_t m_lastLeafGameVersion = 0;
    uint64_t m_lastAccountStatusVersion = 0;
    StatsApiConfig::Connection m_onboardingConnection = StatsApiConfig::Connection::Disconnected;
    StatsApiConfig::Connection m_dashboardConnection = StatsApiConfig::Connection::Disconnected;
    bool m_lastSecondMonitor = false;
    bool m_lastShowMenu = false;
    WindowMotion m_settingsMotion;
    int m_appliedMotionLevel = -1;
    LayoutMotion m_layoutMotion;
    ControlMotion m_controlMotion;
    DashboardMotion m_dashboardMotion;
    InsightsMotion m_insightsMotion;
    RecapMotion m_recapMotion;
    AccountsMotion m_accountsMotion;
    DepartureMotion m_toastExit;
    DepartureMotion m_cardExit;
    double m_rankLegEnd = 0;
    NumberMotion m_numberMotion;
    std::string m_numbersAccount;
    Flourish::Kind m_flourish = Flourish::Kind::None;
    double m_flourishEnd = 0;
    int m_logoClicks = 0;
    int64_t m_lastLogoClickMs = 0;
    int m_wizardDirection = 0;
    bool m_sessionViewShown = false;
    bool m_sessionViewGraph = false;
    bool m_lastLayoutEdit = false;
    uint64_t m_lastRuntimeStructuralHash = 0;
    uint64_t m_lastRenderConfigHash = 0;
    uint64_t m_lastSettingsHash = 0;
    uint64_t m_lastSettingsRosterHash = 0;
    bool m_hasSettingsRosterHash = false;
    uint64_t m_lastSettingsRosterMetadataVersion = std::numeric_limits<uint64_t>::max();
    SettingsPage m_lastSettingsRosterPage = SettingsPage::Display;
    RmlLiveModel m_liveModel;

    SettingsPage m_settingsPage = SettingsPage::Display;
    int m_searchSelection = -1;
    std::set<std::string> m_openSettingsGroups;
    SettingsPages::StatGroup m_statGroup = SettingsPages::StatGroup::Session;
    bool m_showBallchasingToken = false;
    bool m_showCardDetails = false;
    bool m_showAdvancedAppearance = false;
    DashboardLayout::WidgetId m_cardTextWidget = DashboardLayout::WidgetId::LiveRoster;
    std::string m_settingsSearch;
    bool m_confirmReplayUploads = false;
    bool m_confirmDeleteHistory = false;
    bool m_confirmRotateKey = false;
    std::shared_ptr<const LocalHistoryReview> m_historyReview;
    std::string m_historyReviewError;
    Rml::ObserverPtr<Rml::Element> m_dataReviewOpener;
    std::optional<database::AutoBackup::Entry> m_confirmRestore;
    std::optional<std::vector<database::AutoBackup::Entry>> m_backups;
    bool m_loadBackups = true;
    bool m_storageWarningVisible = false;
    bool m_whatsNew = false;
    bool m_whatsNewMore = false;
    bool m_showUpdatePrompt = false;
    std::optional<std::string> m_promptedUpdateVersion;
    bool m_accountPromptPending = false;
    bool m_accountOfferOpenedMenu = false;
    bool m_promptsDeferred = false;
    bool m_statsApiStartupPending = false;
    StatsApiPrompt m_statsApiPrompt = StatsApiPrompt::Hidden;
    bool m_sessionExpired = false;
    bool m_sessionExpiredPrompt = false;
    bool m_dejaVuPrompt = false;
    bool m_sharePrompt = false;
    bool m_sharePromptRendered = false;
    std::optional<PollPrompt> m_poll;
    bool m_pollMarkedSeen = false;
    std::optional<uint64_t> m_pollRefreshSequence;
    // Players who just went through onboarding are asked on a later launch.
    bool m_onboardedThisRun = false;
    int m_dejaVuPlayers = 0;
    std::string m_dejaVuPath;
    std::string m_dejaVuAccount;
    std::vector<RmlUiDetail::SelectOption> m_dejaVuAccounts;
    bool m_pointerPressed = false;
    std::string m_pendingBallchasingToken;
    std::string m_statsApiPathError;
    struct Notice {
        std::string message, title;
        int64_t untilMs;
        Toast kind;
        bool compact;
        int count = 1;
        Rml::ObserverPtr<Rml::Element> element;
        float oldTop = 0;
        std::function<void()> undo = {};
    };
    static std::string ToastRml(const Notice& notice);
    std::vector<Notice> m_notices;
    bool m_noticeReflow = false;
    // rows that fill the dashboard column
    int m_previousGamesFit = 0;
    uint64_t m_tournamentVersion = 0;
    int64_t m_tournamentMinute = -1;
    Tournaments::ReminderTracker m_tournamentReminder;
    std::string m_tournamentPlayer;
    int64_t m_lastTournamentWinAt = 0;
    int64_t m_tournamentAdvancedSlot = 0;
    uint64_t m_lastInsightsSeasonRevision = 0;
    uint64_t m_lastSeasonAccountsVersion = 0;
    int64_t m_insightsSeasonMinute = -1;
    uint64_t m_lastHistorySeasonRevision = 0;
    int m_historyFilterSeason = 0;
    bool m_historySeasonFiltersEnabled = false;
    int m_seasonRecapSelection = 0;
    std::optional<SeasonRecord> m_currentSeason;
    bool m_rebuildingUi = false;
    bool m_dpiRebuildPending = false;
    bool m_renderDirty = true;
    bool m_interactionUpdatePending = false;
    std::chrono::steady_clock::time_point m_nextRmlUpdateAt = std::chrono::steady_clock::time_point::max();
    std::optional<int64_t> m_nextVisibilityWakeMs;
    bool m_deferredSelectRebuild = false;
    bool m_deferredSettingsRefresh = false;
    uint64_t m_lastLocalConfigRevision = 0;

    // Replayed after an overlay DOM rebuild so RmlUi immediately resolves the
    // new hover chain instead of briefly falling back to the arrow cursor.
    bool m_hasPointerPosition = false;
    bool m_pointerReplayPending = false;
    int m_lastPointerX = 0;
    int m_lastPointerY = 0;

    // Settings is a movable native-style panel. Coordinates are kept in context
    // pixels so dragging remains stable regardless of RmlUi dp scaling.
    bool m_settingsPositioned = false;
    float m_settingsX = 0.0f;
    float m_settingsY = 0.0f;

    std::shared_ptr<RemoteConfig> m_remoteConfig;
    std::shared_ptr<Tournaments::TournamentScheduleService> m_tournamentService;
    std::shared_ptr<TelemetryManager> m_telemetry;

    BackgroundTaskService m_backgroundTaskService;
    BackgroundTaskService m_backupListTask;
    BackgroundTaskService m_statsApiCheck;
    uint64_t m_statsApiGeneration = 0;
    std::optional<bool> m_pendingStatsApiCheck;
    InputCaptureService m_inputCaptureService;
    FontService m_fontService;
};
