#pragma once

#include <optional>
#include <string>
#include <vector>

#include "core/game/MmrCategories.hpp"
#include "core/state/SessionState.hpp"
#include "ui/UiStatus.hpp"

struct ConfigData;
class EntitlementService;
class SummaryService;
class PollService;
struct LiveMatchSnapshot;

struct StartupNotice {
    std::string text;
    bool error = false;
};

struct ControllerDevice {
    std::string id;
    std::string name;
    int instance = -1;
    bool mapped = false;
    bool operator==(const ControllerDevice&) const = default;
};

struct UiPresentation {
    std::vector<StartupNotice> startupNotices;
    // set by the app, so UI tests never depend on the current release notes
    bool announceUpdates = false;

    bool showOverlay = false;
    bool showMenu = false;
    bool h2hExpanded = false;
    bool showSessionView = false;
    bool showGraphView = false;
    bool dashboardLayoutEditMode = false;
    int graphOffset = 0;
    int lifetimeGraphPointCount = 0;
    bool showLifetimeGraph = false;
    std::string graphAccount;
    MmrCategory rosterMmrCategory = MmrCategory::Best;
    MmrCategory graphMmrCategory = MmrCategory::TwoVTwo;
    MmrCategory rankProgressMmrCategory = MmrCategory::TwoVTwo;

    int lastKeyboardKeyPressed = -1;
    std::string shortcutError;
    bool globalShortcutUnavailable = false;
    std::vector<ControllerDevice> controllerDevices;
    uint64_t controllerRevision = 0;
    int controllerInstance = -1;
    bool controllerIsGameController = false;
    bool controllerConnected = false;
    std::string controllerDebugName;

    bool updateDownloading = false;
    bool appExitRequested = false;

    void UpdateRankCategories(const ConfigData& config, const LiveMatchSnapshot& match);
    void SelectRosterCategory(MmrCategory category, uint64_t matchGeneration);
    void SelectGraphCategory(MmrCategory category, uint64_t matchGeneration);

  private:
    std::optional<uint64_t> m_rosterOverride;
    std::optional<uint64_t> m_graphOverride;
    std::optional<MmrCategory> m_lastPlayedCategory;
    std::optional<MmrCategory> m_selectedRoster;
    std::optional<MmrCategory> m_selectedGraph;
};

class UiState : public SessionState {
  public:
    using SessionState::SessionState;

    UiPresentation ui;
    std::shared_ptr<EntitlementService> entitlements;
    std::shared_ptr<SummaryService> summaries;
    std::shared_ptr<PollService> polls;
    const std::shared_ptr<UiStatus> status = std::make_shared<UiStatus>();

    void SetOverlayVisible(bool visible) {
        ui.showOverlay = visible;
        PublishInputView();
    }

    void SetGraphVisible(bool visible) {
        ui.showGraphView = visible;
        PublishInputView();
    }

  private:
    void PublishInputView() {
        status->inputView.store((ui.showOverlay ? UiStatus::OverlayHeldView : 0u) |
                                    (ui.showGraphView ? UiStatus::GraphView : 0u),
                                std::memory_order_relaxed);
    }
};
