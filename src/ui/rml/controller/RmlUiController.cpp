#include "ui/rml/RmlUiPch.hpp"
#include "utils/DisplayText.hpp"
#include "ui/rml/widgets/TournamentWidget.hpp"
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include "ui/rml/controller/RmlUiController.hpp"
#include "ui/rml/controller/UiMotion.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "core/session/SessionCore.hpp"
#include "core/accounts/AccountManager.hpp"
#include <mmsystem.h>
#include <shobjidl.h>
#include <commdlg.h>

#include "core/config/AppVersion.hpp"
#include "utils/Storage.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "core/config/StatsApiIni.hpp"
#include "database/AutoBackup.hpp"
#include "database/DatabaseDetail.hpp"
#include "database/DatabaseManager.hpp"
#include "ui/UiState.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include "network/telemetry/SummaryService.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "network/api/AccountClient.hpp"
#include "network/api/RemoteConfig.hpp"
#include "ui/Formatting.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/backend/RmlInputWin32.hpp"
#include "ui/rml/widgets/RmlMmrGraphLines.hpp"

#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/streaming/StreamingUrls.hpp"

using namespace RmlUiDetail;

namespace {
    const Rml::Tween kLinear(Rml::Tween::Linear);

    Rml::Property OpacityOf(float value) {
        return Rml::Property(value, Rml::Unit::NUMBER);
    }

    void SlideNewGames(Rml::ElementDocument& document, int added) {
        const float dp = document.GetContext()->GetDensityIndependentPixelRatio();
        Rml::ElementList lists;
        document.GetElementsByClassName(lists, "previous-games-list");
        for (auto* list : lists) {
            Rml::ElementList rows;
            list->GetElementsByClassName(rows, "match-data");
            if (!list->IsVisible(true) || static_cast<int>(rows.size()) <= added) continue;
            const float distance = rows[added]->GetAbsoluteTop() - rows[0]->GetAbsoluteTop();
            for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
                UiMotion::Slide(*rows[i], 0.f, -distance / dp, 0.26f);
                if (i < added) UiMotion::Fade(*rows[i], 0.f, 0.22f, 0.08f);
            }
        }
    }

    void SweepRankBar(Rml::Element& track, float delay, float seconds) {
        using Rml::Transforms::Translate2D;
        auto& shine = *track.QuerySelector(".rank-progress-shine");
        const float width = shine.GetClientWidth();
        UiMotion::Sequence(shine, Rml::PropertyId::Transform, Rml::Transform::MakeProperty({Translate2D(-width, 0.f)}),
                           {{Rml::Transform::MakeProperty({Translate2D(track.GetClientWidth(), 0.f)}), seconds, Rml::Tween(Rml::Tween::Sine, Rml::Tween::InOut)}}, delay);
        UiMotion::Sequence(shine, Rml::PropertyId::Opacity, OpacityOf(0.f), {{OpacityOf(0.8f), 0.02f, kLinear}, {OpacityOf(0.8f), seconds - 0.02f, kLinear}}, delay);
    }

    void CelebrateRank(Rml::ElementDocument& document, bool tier) {
        using Rml::Transforms::Scale2D;
        const float size = tier ? 1.5f : 1.25f;
        Rml::ElementList bars;
        document.GetElementsByClassName(bars, "rank-progress");
        for (auto* bar : bars) {
            if (!bar->IsVisible(true)) continue;
            UiMotion::Sequence(*bar->QuerySelector(".rank-progress-tier"), Rml::PropertyId::Transform, Rml::Transform::MakeProperty({Scale2D(1.f, 1.f)}),
                               {{Rml::Transform::MakeProperty({Scale2D(size, size)}), 0.09f, Rml::Tween(Rml::Tween::Cubic, Rml::Tween::Out)},
                                {Rml::Transform::MakeProperty({Scale2D(1.f, 1.f)}), tier ? 0.36f : 0.22f, Rml::Tween(Rml::Tween::Sine, Rml::Tween::InOut)}});
            if (auto* glow = bar->QuerySelector(".rank-progress-glow"); tier && glow)
                UiMotion::Sequence(*glow, Rml::PropertyId::Opacity, OpacityOf(0.f), {{OpacityOf(0.5f), 0.05f, kLinear}, {OpacityOf(0.f), 0.45f, Rml::Tween(Rml::Tween::Quadratic, Rml::Tween::Out)}});
        }
    }

    // Transforms only. Animating width would lay out the whole document on every frame.
    void PlayRankLeg(Rml::ElementDocument& document, RmlLiveModel::RankLeg leg) {
        const float percentDp = 0.01f / document.GetContext()->GetDensityIndependentPixelRatio();
        const float rest = std::max(leg.from, leg.to);
        Rml::ElementList tracks;
        document.GetElementsByClassName(tracks, "rank-progress-track");
        for (auto* track : tracks) {
            UiMotion::Finish(*track);
            if (leg.from == leg.to || !track->IsVisible(true)) continue;
            const float step = track->GetClientWidth() * percentDp;
            for (const char* part : {".rank-progress-fill", ".rank-progress-marker"})
                UiMotion::Shift(*track->QuerySelector(part), (leg.from - rest) * step, (leg.to - rest) * step, leg.seconds);
            if (leg.hold > 0.f) SweepRankBar(*track, leg.seconds, leg.hold);
        }
        if (leg.promoted != RmlLiveModel::Promotion::None) CelebrateRank(document, leg.promoted == RmlLiveModel::Promotion::Tier);
    }
}

RmlUiController::RmlUiController(std::shared_ptr<UiState> state,
                                 std::shared_ptr<DatabaseManager> dbManager,
                                 std::shared_ptr<AccountManagerService> accounts,
                                 std::shared_ptr<RemoteConfig> remoteConfig,
                                 std::shared_ptr<Tournaments::TournamentScheduleService> tournamentService,
                                 std::shared_ptr<TelemetryManager> telemetry,
                                 std::shared_ptr<AccountClient> accountClient)
    : m_state(std::move(state)), m_dbManager(std::move(dbManager)), m_accountsService(std::move(accounts)),
      m_accountClient(std::move(accountClient)), m_remoteConfig(std::move(remoteConfig)), m_tournamentService(std::move(tournamentService)), m_telemetry(std::move(telemetry)),
      m_systemInterface(nullptr) {
    if (m_state) m_lastShowMenu = m_state->ui.showMenu;
}

RmlUiController::~RmlUiController() {
    Shutdown();
}

bool RmlUiController::Initialize(HWND hwnd, ID3D11Device* device, ID3D11DeviceContext* context, int width, int height, float dpiScale) {
    Shutdown();
    m_hwnd = hwnd;
    m_width = std::max(width, 1);
    m_height = std::max(height, 1);
    m_dpiScale = SanitizedScale(dpiScale);
    m_systemInterface.SetWindow(hwnd);

    if (!m_renderInterface.Initialize(device, context, m_width, m_height)) return false;
    m_d3dContext = context;
    Rml::SetSystemInterface(&m_systemInterface);
    Rml::SetRenderInterface(&m_renderInterface);
    Rml::SetFileInterface(&m_fileInterface);
    m_rmlInterfacesInstalled = true;
    if (!Rml::Initialise()) {
        Shutdown();
        return false;
    }
    m_rmlInitialized = true;

    m_graphLineInstancer = std::make_unique<RmlMmrGraphLineInstancer>(m_graphUpgradeLayoutDirty);
    Rml::Factory::RegisterElementInstancer("mmrgraphlines", m_graphLineInstancer.get());
    Rml::Factory::RegisterElementInstancer("mmrgraphupgradelabel", m_graphLineInstancer.get());

    m_context = Rml::CreateContext("omnistats", Rml::Vector2i(m_width, m_height));
    if (!m_context) {
        Shutdown();
        return false;
    }
    m_config = Config::Read();
    UpdateMotionPreference();
    if (!m_liveModel.Create(m_context) ||
        !m_insights.model.Create(m_context) || !m_history.model.Create(m_context) || !m_accounts.model.Create(m_context) || !m_playerProfile.model.Create(m_context) || !m_playerNote.model.Create(m_context) || !m_onboarding.model.Create(m_context)) {
        Shutdown();
        return false;
    }

    // Resolve `dp` lengths and font sizes against the target monitor from the
    // first document layout instead of loading once at RmlUi's default 1.0
    // density and correcting it afterwards.
    SetDpiScale(m_dpiScale);

    if (!m_fontService.LoadBundledFonts()) {
        Shutdown();
        return false;
    }

    m_fileInterface.SetOverrideDirectory(RmlDevDirectory());
    m_document = m_context->LoadDocument("res://main.rml");
    if (!m_document) {
        Shutdown();
        return false;
    }
    m_document->Show();
    CaptureBaseStyleSheet();
    LoadViewDocuments();

    for (const char* event : {"click", "change", "input", "mousedown", "mousemove", "mouseup"}) {
        m_context->AddEventListener(event, this);
    }
    m_context->AddEventListener("blur", this, true);
    SnapshotState();
    SyncPromptVisibility();
    UpdateThemeProperties();
    if (!m_config.second_monitor_mode) {
        SetRootRml("dashboard-root", "");
    } else {
        SetRootRml("overlay-root", "");
    }
    if (!m_config.onboarding_completed || !Config::HasCurrentConsent(m_config)) {
        ShowOnboarding();
    } else {
        CheckAccountLinkPrompt();
        OpenStatsApiFixIfNeeded();
    }
    RefreshProStatus();
    RebuildVisibleUi(true);
    return true;
}

void RmlUiController::Shutdown() {
    if (m_context) {
        for (const char* event : {"click", "change", "input", "mousedown", "mousemove", "mouseup"}) {
            m_context->RemoveEventListener(event, this);
        }
        m_context->RemoveEventListener("blur", this, true);
        m_settingsMotion = {};
        m_dashboardMotion = {};
        m_layoutMotion = {};
        m_controlMotion = {};
        m_notices.clear();
        m_storageWarningVisible = false;
        m_noticeReflow = false;
        m_insightsMotion.Reset();
        m_recapMotion = {};
        m_accountsMotion = {};
        m_toastExit = {};
        m_cardExit = {};
        m_summaryKey = 0;
        m_rankLegEnd = 0;
        m_wizardDirection = 0;
        m_context = nullptr;
        m_document = nullptr;
        m_toastDocument = nullptr;
        m_insights.Hide();
        m_proPanel.Hide();
        m_sessionRecapDismissAtMs.reset();
        m_onboarding.Hide();
        m_history.Hide();
        m_accounts.Hide();
        m_playerProfile.Hide();
        m_playerNote.Hide();
        m_liveModel.Reset();
        m_insights.model.Reset();
        m_history.model.Reset();
        m_accounts.model.Reset();
        m_playerProfile.model.Reset();
        m_playerNote.model.Reset();
        m_onboarding.model.Reset();
        CloseViewDocuments();
    }
    ShutdownBackgroundTasks();
    m_inputCaptureService.FinishCapture(m_state);
    if (m_rmlInitialized) {
        Rml::Shutdown();
        m_rmlInitialized = false;
    }
    // RmlUi stores these interfaces as global raw pointers. Clear the pointers
    // installed by this controller even if Rml::Initialise() failed before
    // m_rmlInitialized became true. Headless/uninitialized controller instances
    // must not disturb interfaces owned by another live RmlUi host.
    if (m_rmlInterfacesInstalled) {
        Rml::SetFileInterface(nullptr);
        Rml::SetRenderInterface(nullptr);
        Rml::SetSystemInterface(nullptr);
        m_rmlInterfacesInstalled = false;
    }

    // Factory registrations are non-owning; keep the instancer alive through
    // Rml::Shutdown(), then release it after the factory has torn down.
    m_graphLineInstancer.reset();
    m_renderInterface.Shutdown();
    m_d3dContext = nullptr;
    m_systemInterface.SetWindow(nullptr);
    m_hwnd = nullptr;
}

void RmlUiController::ShutdownBackgroundTasks() {
    m_pendingStatsApiCheck.reset();
    m_statsApiCheck.Shutdown();
    m_backupListTask.Shutdown();
    m_backgroundTaskService.Shutdown();
}

void RmlUiController::UpdateMotionPreference() {
    BOOL enabled = FALSE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0);
    m_appliedMotionLevel = m_config.motion_level;
    const bool motion = enabled && m_appliedMotionLevel > 0;
    const bool full = motion && m_appliedMotionLevel == 2;
    if (!full && UiMotion::Full(m_context)) {
        for (int i = 0; i < m_context->GetNumDocuments(); ++i)
            UiMotion::Finish(*m_context->GetDocument(i));
    }
    m_context->ActivateTheme("motion", motion);
    m_context->ActivateTheme("full-motion", full);
    RequestRender();
}

void RmlUiController::Resize(int width, int height, float dpiScale) {
    m_layoutDrag.Cancel();
    const bool sizeChanged = m_width != std::max(width, 1) || m_height != std::max(height, 1);
    m_width = std::max(width, 1);
    m_height = std::max(height, 1);
    m_renderInterface.SetViewport(m_width, m_height);
    if (m_context) m_context->SetDimensions(Rml::Vector2i(m_width, m_height));
    const float oldDpi = m_dpiScale;
    SetDpiScale(dpiScale);
    if (sizeChanged && m_dpiScale == oldDpi) {
        m_renderDirty = true;
        m_settingsPositioned = false;
        // Card positions are clamped to the viewport, even across equal-DPI displays.
        if (!m_config.second_monitor_mode && m_document) {
            m_dpiRebuildPending = true;
            RebuildVisibleUi(true);
        } else if (m_state && m_state->ui.showMenu) {
            RebuildSettings();
        }
    }
}

void RmlUiController::SetDpiScale(float dpiScale) {
    const float previous = m_dpiScale;
    m_dpiScale = SanitizedScale(dpiScale);
    m_appliedUiScale = SanitizedUiScale(m_config.ui_scale);
    if (m_context) m_context->SetDensityIndependentPixelRatio(m_dpiScale * m_appliedUiScale);
    if (m_dpiScale != previous) {
        m_settingsPositioned = false;
        m_renderDirty = true;
        if (m_document) {
            m_dpiRebuildPending = true;
            RebuildVisibleUi(true);
        }
    }
}

bool RmlUiController::ProcessWindowMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_SETTINGCHANGE && m_context) {
        UpdateMotionPreference();
        return false;
    }
    if (message == WM_KEYDOWN) m_accountOfferOpenedMenu = false;
    if (message == WM_MOUSELEAVE || message == WM_KILLFOCUS) {
        m_hasPointerPosition = false;
        if (m_insights.IsVisible()) m_renderDirty |= m_insights.model.Review().Hover(-1);
    }
    if (message == WM_KEYDOWN && m_insights.IsVisible() && m_insights.model.CurrentTab() == InsightsView::Tab::Recap &&
        !m_onboarding.IsVisible() && !m_playerNote.IsVisible() && !m_playerProfile.IsVisible() && !m_proPanel.IsVisible() && !m_history.IsVisible() && !m_accounts.IsVisible() &&
        (wParam == VK_LEFT || wParam == VK_RIGHT || wParam == VK_HOME || wParam == VK_END)) {
        auto& review = m_insights.model.Review();
        if (review.Count()) {
            const int previous = review.Selected();
            if (wParam == VK_HOME || wParam == VK_END)
                review.Select(wParam == VK_HOME ? 0 : review.Count() - 1);
            else
                review.Step(wParam == VK_LEFT ? -1 : 1);
            m_recapMotion.Match(previous, review.Selected());
            if (m_sessionRecapDismissAtMs) m_sessionRecapDismissAtMs = SteadyNowMs() + kSessionRecapIdleTimeoutMs;
            m_renderDirty = true;
            return true;
        }
    }
    if (message == WM_KEYDOWN && wParam == VK_ESCAPE && m_layoutDrag.m_drag.kind != DragKind::None) {
        m_layoutDrag.Cancel();
        if (hwnd && GetCapture() == hwnd) ReleaseCapture();
        m_renderDirty = true;
        return true;
    }
    // Normal mouse-up clears the pressed flag before ReleaseCapture sends WM_CAPTURECHANGED.
    if (message == WM_KILLFOCUS || message == WM_CANCELMODE || (message == WM_CAPTURECHANGED && m_pointerPressed))
        m_layoutDrag.Cancel();
    // Losing the button (focus change or capture loss) never delivers `mouseup`,
    // so release the rebuild hold here or live updates would stay frozen.
    if (message == WM_KILLFOCUS || message == WM_CAPTURECHANGED || message == WM_LBUTTONUP) m_pointerPressed = false;
    // Ctrl+Shift+R reloads RML/RCSS from the development resource directory.
    if (message == WM_KEYDOWN && wParam == 'R' && !m_fileInterface.OverrideDirectory().empty() &&
        (GetKeyState(VK_CONTROL) & 0x8000) != 0 && (GetKeyState(VK_SHIFT) & 0x8000) != 0) {
        ReloadUiResources();
        return true;
    }
    if (message == WM_KEYDOWN && wParam == 'Z' && (GetKeyState(VK_CONTROL) & 0x8000) && !m_inputCaptureService.IsCapturing() &&
        !dynamic_cast<Rml::ElementFormControlInput*>(m_context->GetFocusElement()) && UndoToast()) return true;
    if (message == WM_KEYDOWN && wParam == VK_ESCAPE && m_inputCaptureService.IsCapturing()) return false;
    if (message == WM_KEYDOWN && wParam == VK_ESCAPE && m_playerNote.IsVisible() && !m_onboarding.IsVisible()) {
        RequestClosePlayerNote();
        return true;
    }
    if (message == WM_KEYDOWN && wParam == VK_ESCAPE && m_playerProfile.IsVisible() && !m_onboarding.IsVisible()) {
        HidePlayerProfile();
        return true;
    }
    if (message == WM_KEYDOWN && wParam == VK_ESCAPE && m_proPanel.IsVisible() && !m_onboarding.IsVisible()) {
        HideProPanel();
        return true;
    }
    if (message == WM_KEYDOWN && wParam == VK_ESCAPE && m_insights.IsVisible() && !m_onboarding.IsVisible()) {
        HideInsights();
        return true;
    }
    if (message == WM_KEYDOWN && wParam == VK_ESCAPE && m_history.IsVisible() && !m_onboarding.IsVisible()) {
        if (m_history.model.IsDetailOpen()) {
            HandleHistoryAction("history-close-detail", nullptr);
        } else {
            HideHistory();
        }
        return true;
    }
    if (message == WM_KEYDOWN && wParam == VK_ESCAPE && m_accounts.IsVisible() && !m_onboarding.IsVisible()) {
        if (m_accounts.model.IsAddOpen()) {
            m_accounts.model.CloseAdd();
            m_renderDirty = true;
        } else if (m_accounts.model.IsImportOpen()) {
            m_accounts.model.CloseImport();
            m_renderDirty = true;
        } else if (m_accounts.model.IsDetailOpen()) {
            HandleAccountsAction("accounts-close-detail", nullptr);
        } else {
            HideAccounts();
        }
        return true;
    }
    if (message == WM_KEYDOWN && m_state && m_state->ui.showMenu && !m_inputCaptureService.IsCapturing() &&
        (wParam == VK_ESCAPE || wParam == VK_RETURN || wParam == VK_UP || wParam == VK_DOWN ||
         (wParam == 'F' && (GetKeyState(VK_CONTROL) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000)))) {
        auto* prompt = Root("prompt-root");
        const bool blocked = (prompt && prompt->GetFirstChild() && prompt->IsVisible(true)) ||
                             std::ranges::any_of(ModalDocuments(), &ModalDocument::IsVisible);
        if (!blocked && (m_confirmReplayUploads || m_confirmDeleteHistory || m_confirmRotateKey || m_confirmRestore)) {
            if (wParam == VK_ESCAPE) {
                m_confirmReplayUploads = m_confirmRotateKey = false;
                CancelDataReview();
                return true;
            }
            if (m_confirmDeleteHistory && (wParam == VK_UP || wParam == VK_DOWN)) {
                if (auto* review = Root("settings-root")->QuerySelector(".history-review")) {
                    review->SetScrollTop(review->GetScrollTop() + (wParam == VK_DOWN ? 40.f : -40.f) * m_dpiScale);
                    m_renderDirty = true;
                    return true;
                }
            }
        } else if (!blocked) {
            auto* root = Root("settings-root");
            auto* search = root ? dynamic_cast<Rml::ElementFormControlInput*>(root->QuerySelector(".settings-search")) : nullptr;
            if (search && wParam == 'F') {
                search->Focus();
                search->Select();
                m_renderDirty = true;
                return true;
            }
            if (search && !m_settingsSearch.empty()) {
                if (wParam == VK_ESCAPE) {
                    m_settingsSearch.clear();
                    RebuildSettings();
                    search->Focus();
                    return true;
                }
                if ((wParam == VK_RETURN || wParam == VK_UP || wParam == VK_DOWN) && m_context->GetFocusElement() == search &&
                    m_settingsSearch.find_first_not_of(" \t\r\n") != std::string::npos) {
                    // The last character and Enter can arrive before the next render tick.
                    const auto hash = SettingsHash(false);
                    if (m_lastSettingsHash != hash) RebuildSettings(hash);
                    Rml::ElementList results;
                    root->QuerySelectorAll(results, ".settings-nav [data-action='settings-page']");
                    const int count = static_cast<int>(results.size());
                    if (!count) return true;
                    if (wParam == VK_RETURN) {
                        if (count == 1)
                            results.front()->Click();
                        else if (m_searchSelection >= 0 && m_searchSelection < count)
                            results[m_searchSelection]->Click();
                    } else {
                        if (m_searchSelection >= 0 && m_searchSelection < count) results[m_searchSelection]->SetClass("active", false);
                        m_searchSelection = wParam == VK_DOWN ? (m_searchSelection + 1) % count : (m_searchSelection <= 0 ? count - 1 : m_searchSelection - 1);
                        auto* selected = results[m_searchSelection];
                        selected->SetClass("active", true);
                        selected->ScrollIntoView(false);
                        m_renderDirty = true;
                    }
                    return true;
                }
            }
        }
    }
    if (message == WM_KEYDOWN && wParam == VK_ESCAPE) return false;
    // The overlay can be shown without activation. A user click in an
    // interactive window must also establish native keyboard focus before
    // RmlUi focuses a text field; otherwise Windows may send keys elsewhere.
    if (message == WM_LBUTTONDOWN && hwnd && WantsInteraction() && IsWindowVisible(hwnd) &&
        IsWindowEnabled(hwnd) && GetFocus() != hwnd) {
        SetFocus(hwnd);
    }
    if (message == WM_KILLFOCUS && m_proPricingUntil) m_proPricingAway = true;
    const auto slider = message == WM_KEYDOWN && (wParam == VK_LEFT || wParam == VK_RIGHT)
                            ? ControlMotion::CaptureSlider(m_context)
                            : ControlMotion::Slider{};
    const bool tab = message == WM_KEYDOWN && wParam == VK_TAB;
    if (tab) LimitTabToFront(true);
    const bool handled = RmlInputWin32::ProcessWindowMessage(m_context, hwnd, message, wParam, lParam);
    if (tab) LimitTabToFront(false);
    if (slider.bar) slider.Play();
    if (message == WM_LBUTTONUP) m_layoutDrag.Cancel();
    // Hover/focus/scroll state can change RmlUi pseudo-classes without touching
    // application data, so any input consumed by RmlUi requests a new frame.
    if (handled || message == WM_KILLFOCUS || message == WM_SETFOCUS || message == WM_CAPTURECHANGED)
        m_renderDirty = true;
    return handled;
}

void RmlUiController::LimitTabToFront(bool limit) {
    if (!m_document || !m_state) return;
    const auto* prompt = Root("prompt-root");
    const bool prompted = prompt->GetFirstChild() != nullptr;
    const bool confirming = m_confirmReplayUploads || m_confirmDeleteHistory || m_confirmRotateKey || m_confirmRestore;
    for (const char* id : {"dashboard-root", "overlay-root"})
        Root(id)->SetClass("tab-blocked", limit && (prompted || m_state->ui.showMenu));
    Root("settings-root")->SetClass("tab-blocked", limit && prompted);
    if (auto* window = Root("settings-root")->QuerySelector(".settings-window")) window->SetClass("tab-blocked", limit && confirming);
    // the search reads computed styles
    if (limit) m_context->Update();
}

bool RmlUiController::ApplyMouseCursor() {
    return m_systemInterface.ApplyMouseCursor();
}

void RmlUiController::Render() {
    if (!m_context) return;
    if (m_nextVisibilityWakeMs.has_value() && SteadyNowMs() >= *m_nextVisibilityWakeMs) {
        RebuildVisibleUi(false, false);
    }
    bool closing = false;
    for (auto* view : ModalDocuments())
        closing |= view->AdvanceExit();
    if (m_settingsMotion.Leaving()) {
        if (m_settingsMotion.Finish(*Root("settings-root")))
            SetRootRml("settings-root", "");
        else
            closing = true;
    }
    if (m_toastExit.Due()) {
        for (auto& notice : m_notices)
            if (notice.element) notice.oldTop = notice.element->GetAbsoluteTop();
        m_toastExit.RemoveDue();
        m_noticeReflow = true;
    }
    m_cardExit.RemoveDue();
    closing |= m_toastExit.Active() || m_cardExit.Active();
    const double elapsed = Rml::GetSystemInterface()->GetElapsedTime();
    if (m_rankLegEnd > 0 && (elapsed >= m_rankLegEnd || !UiMotion::Full(m_context))) {
        m_rankLegEnd = 0;
        m_liveModel.FinishRankLeg();
    }
    m_recapMotion.BeforeUpdate(m_context, m_insights.model);
    m_context->Update();
    bool refit = FitPreviousGames();
    refit |= FitOverlayCards();
    if (refit) m_context->Update();
    const bool sessionMotion = PlaySessionChanges();
    m_layoutMotion.Prune();
    m_controlMotion.Advance();
    bool updateMotion = std::exchange(m_graphUpgradeLayoutDirty, false);
    if (m_layoutMotion.Pending()) {
        m_layoutMotion.Play(Root("settings-root"));
        updateMotion = true;
    }
    if (std::exchange(m_noticeReflow, false) && UiMotion::Full(m_context)) {
        const float dp = m_context->GetDensityIndependentPixelRatio();
        for (auto& notice : m_notices) {
            if (notice.element && notice.oldTop > 0.f) {
                const float delta = notice.oldTop - notice.element->GetAbsoluteTop();
                if (std::abs(delta) > 0.5f) {
                    UiMotion::Slide(*notice.element.get(), 0.f, delta / dp, 0.20f);
                    updateMotion = true;
                }
            }
            notice.oldTop = 0.f;
        }
    }
    if (m_dashboardMotion.Pending())
        updateMotion |= m_dashboardMotion.Play(Root("dashboard-root"), !m_snap.live->inMatch && !(m_state && m_state->ui.showMenu));
    if (m_history.IsVisible()) updateMotion |= m_history.model.motion.Apply(*m_history.Document());
    updateMotion |= m_insightsMotion.Apply(m_insights, m_proPanel, m_proJob.valid());
    updateMotion |= m_recapMotion.Update(m_insights.Document(), m_insights.model);
    if (m_accounts.IsVisible()) updateMotion |= m_accountsMotion.Apply(*m_accounts.Document());
    if (const int direction = std::exchange(m_wizardDirection, 0); direction && m_onboarding.IsVisible()) {
        Rml::ElementList pages;
        m_onboarding.Document()->QuerySelectorAll(pages, ".view-body");
        for (auto* page : pages)
            if (page->IsVisible(true)) UiMotion::Slide(*page, 8.f * static_cast<float>(direction), 0.f, 0.14f);
        updateMotion = true;
    }
    if (const auto leg = m_liveModel.TakeRankLeg()) {
        PlayRankLeg(*m_document, *leg);
        // Hand over just before the bars stop, so their released transforms are never drawn at the old position.
        m_rankLegEnd = leg->from != leg->to ? elapsed + leg->seconds + leg->hold - 0.01 : 0;
        updateMotion = true;
    }
    if (m_flourishEnd > 0 && elapsed >= m_flourishEnd) {
        m_flourishEnd = 0;
        for (const char* root : {"dashboard-root", "overlay-root"})
            Flourish::Clear(*Root(root));
        updateMotion = true;
    }
    updateMotion |= PlayFlourish(elapsed);
    updateMotion |= sessionMotion;
    if (updateMotion) m_context->Update();
    if (m_rankLegEnd > 0) m_context->RequestNextUpdate(std::max(0.0, m_rankLegEnd - elapsed));
    if (m_flourishEnd > 0) m_context->RequestNextUpdate(std::max(0.0, m_flourishEnd - elapsed));
    if (m_numberMotion.Active()) m_context->RequestNextUpdate(0);
    if (std::exchange(m_scrollToProTrends, false) && m_insights.IsVisible()) {
        if (auto* trends = m_insights.Document()->GetElementById("pro-trends")) trends->ScrollIntoView(true);
    }
    if (std::exchange(m_scrollToChallengeError, false) && (m_proPanel.IsVisible() || m_insights.IsVisible())) {
        auto* doc = m_proPanel.IsVisible() ? m_proPanel.Document() : m_insights.Document();
        if (auto* message = doc->QuerySelector(".challenge-message"); message && message->IsVisible(true))
            message->ScrollIntoView(true);
    }
    if (std::exchange(m_pointerReplayPending, false) && m_hasPointerPosition) {
        m_rebuildingUi = true;
        m_systemInterface.BeginCursorUpdate();
        ReplayPointerAfterLayout();
        m_systemInterface.EndCursorUpdate();
        m_rebuildingUi = false;
    }
    // GetNextUpdateDelay() is a delay value, not a continuously decreasing
    // timer. Convert it to an absolute deadline immediately after Update().
    // Without this, a finite request such as a caret blink in 0.5 seconds would
    // be observed as "0.5" forever and the context would never be updated
    // again unless some unrelated input/data dirtied the UI.
    const double nextDelay = m_context->GetNextUpdateDelay();
    const auto now = std::chrono::steady_clock::now();
    if (closing || nextDelay <= 0.0) {
        m_nextRmlUpdateAt = now;
    } else if (std::isfinite(nextDelay)) {
        m_nextRmlUpdateAt = now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                      std::chrono::duration<double>(nextDelay));
    } else {
        m_nextRmlUpdateAt = std::chrono::steady_clock::time_point::max();
    }

    // RmlUi emits many small geometry draws. Bind the invariant DX11 pipeline
    // state once per UI frame instead of rebinding shaders/layout/blend/depth
    // for every geometry handle. Per-draw buffers, constants, scissor and
    // texture changes are still applied by the render interface.
    m_renderInterface.BeginFrame();
    const bool rendered = m_context->Render();
    m_renderInterface.EndFrame();
    if (rendered) RecordShownCoaching();
    if (m_sharePrompt && !m_sharePromptRendered) {
        auto* root = Root("prompt-root");
        if (root && root->IsVisible(true) && root->QuerySelector("[data-action='share-prompt-accept']")) {
            m_sharePromptRendered = true;
            m_state->summaries->RecordPrompt(SummaryService::PromptEvent::Displayed);
        }
    }
    if (m_poll && !m_pollMarkedSeen && m_state && m_state->polls) {
        auto* root = Root("prompt-root");
        if (root && root->IsVisible(true) && root->QuerySelector("[data-poll-id]")) {
            m_pollMarkedSeen = true;
            m_state->polls->MarkSeen(m_poll->poll.id);
        }
    }
    m_renderDirty = false;
    if (m_recapCapturePending) ExportRecapPng();
}

bool RmlUiController::ShouldRender() const {
    if (!m_context) return false;
    // Keep the last presented swap-chain image until application data/input
    // changes or RmlUi's previously scheduled update deadline arrives. This
    // preserves transitions, smooth scrolling and caret blinking without
    // forcing static UI through a full Update/Render/Present every frame.
    if (m_renderDirty) return true;
    if (m_nextVisibilityWakeMs.has_value() && SteadyNowMs() >= *m_nextVisibilityWakeMs) return true;
    return std::chrono::steady_clock::now() >= m_nextRmlUpdateAt;
}

void RmlUiController::RequestRender() {
    m_renderDirty = true;
}

bool RmlUiController::IsDashboardCaption(int x, int y) const {
    if (!m_context || y < 0 || y > 34 * m_dpiScale * m_appliedUiScale) return false;
    for (auto* element = m_context->GetElementAtPoint({static_cast<float>(x), static_cast<float>(y)}); element; element = element->GetParentNode()) {
        if (element->HasAttribute("data-action") || element->GetTagName() == "button") return false;
        if (element->IsClassSet("dashboard-topbar")) return true;
    }
    return false;
}

bool RmlUiController::WantsInteraction() const {
    if (!m_state) return false;
    if (m_config.second_monitor_mode || m_layoutDrag.m_drag.kind != DragKind::None || HasExplicitUi()) return true;
    // A pending offer may wake the host, but must not capture input before it renders.
    const bool prompt = m_accountOfferOpenedMenu || m_statsApiPrompt != StatsApiPrompt::Hidden ||
                        m_sessionExpiredPrompt || m_dejaVuPrompt || m_sharePrompt || m_whatsNew || m_insights.IsVisible();
    return prompt && !m_promptsDeferred && !m_state->liveMatch->GetSnapshot()->inMatch;
}

void RmlUiController::Update(const ConfigData& config, bool configChanged, uint64_t configRevision) {
    m_interactionUpdatePending = false;
    // UI event handlers apply their own targeted/structural updates immediately.
    // The render loop observes that Config revision a few microseconds later; do
    // not treat the same revision as a second UI invalidation and rebuild again.
    const bool localConfigEcho = configChanged && configRevision != 0 && configRevision == m_lastLocalConfigRevision;
    bool scaleChanged = false;
    bool themeChanged = false;

    if (configChanged) {
        // Compare against the scale actually pushed into the RmlUi context, not the
        // previous config: a `<select>` change writes the new value into m_config and
        // defers the rest of its work, so a config-to-config comparison would never
        // see the change and the context would keep rendering at the old dp ratio
        // while all geometry was computed for the new one.
        scaleChanged = SanitizedUiScale(config.ui_scale) != m_appliedUiScale;
        themeChanged = !Themes::Equal(Themes::Read(config), Themes::Read(m_config)) || m_fontService.FontsDifferFromApplied(config) ||
                       m_scaledCardFonts != std::ranges::any_of(config.card_text_percent, [](int scale) { return scale != 100; });
        if (config.ballchasing_token != m_config.ballchasing_token) {
            m_pendingBallchasingToken.clear();
            m_showBallchasingToken = false;
        }
        m_config = config;
    }

    if (m_context && m_config.motion_level != m_appliedMotionLevel) UpdateMotionPreference();
    SnapshotState();
    SyncPromptVisibility();
    if (configChanged && !m_config.account_link_prompt_shown && !m_onboarding.IsVisible()) CheckAccountLinkPrompt();

    const bool settingsOpen = m_state && m_state->ui.showMenu;
    if (m_layoutDrag.m_drag.kind != DragKind::None && m_state &&
        (m_lastLayoutEdit != m_state->ui.dashboardLayoutEditMode || m_lastShowMenu != settingsOpen)) {
        m_layoutDrag.Cancel();
        if (m_hwnd && GetCapture() == m_hwnd) ReleaseCapture();
    }
    if (!m_lastShowMenu && settingsOpen) {
        ExternalUpdaterLauncher::StartBackgroundUpdateCheck(
            m_state->status, ExternalUpdaterLauncher::BackgroundUpdateCheckReason::SettingsOpened);
        CheckStatsApi(StatsApiAction::Check, false);
        UpdateInputCapture();
    } else if (m_lastShowMenu && !settingsOpen) {
        m_themeEditor.Revert();
        FinishBindCapture();
        m_showBallchasingToken = false;
        m_pendingBallchasingToken.clear();
        m_confirmReplayUploads = false;
        m_confirmDeleteHistory = false;
        m_confirmRotateKey = false;
        m_confirmRestore.reset();
        m_historyReview.reset();
        m_historyReviewError.clear();
        m_dataReviewOpener = {};
        m_themeEditor.m_editColorKey.clear();
    } else {
        UpdateInputCapture();
    }
    if (scaleChanged) SetDpiScale(m_dpiScale);
    PublishBackgroundTaskCompletion();
    CheckDejaVuPrompt();
    CheckSharePrompt();
    CheckPollPrompt();
    CheckWhatsNew();
    ShowStartupNotices();
    WatchUnsavedMatches();
    // A local checkbox click has already copied the new value into m_config.
    if (themeChanged || m_config.raised_cards != m_appliedRaisedCards) {
        UpdateThemeProperties();
        m_themeEditor.RefreshThemeEditorControls();
    }

    const int64_t nowMs = SteadyNowMs();
    RefreshProStatus();
    RebuildVisibleUi(false, (configChanged && !localConfigEcho) || m_deferredSelectRebuild);
    if (!m_promptsDeferred && m_snap.live->recapSequence > m_lastRecapSequence && m_insights.Document()) {
        m_lastRecapSequence = m_snap.live->recapSequence;
        ShowInsights(InsightsView::Tab::Recap, true);
    }
    if (m_sessionRecapDismissAtMs && (m_snap.live->inMatch || nowMs >= *m_sessionRecapDismissAtMs)) HideInsights();
    RefreshChallengeNote();
    RefreshReplaySaveNote();
    if (m_insights.IsVisible() || m_proPanel.IsVisible()) RefreshInsights(false);
    if (m_history.IsVisible()) RefreshHistory(false);
    if (m_accounts.IsVisible()) RefreshAccounts(false);
    if (m_playerProfile.IsVisible()) RefreshPlayerProfile();
    RefreshPlayerNote();
    if (m_onboarding.IsVisible()) RefreshOnboarding();
}

Rml::Element* RmlUiController::Root(const char* id) const {
    return m_document ? m_document->GetElementById(id) : nullptr;
}

void RmlUiController::ReplayPointerAfterLayout() {
    auto* previousHover = m_context->GetHoverElement();
    m_context->ProcessMouseMove(m_lastPointerX, m_lastPointerY, 0);
    // The new hover chain can dirty tooltip styles after layout has run.
    if (m_context->GetHoverElement() != previousHover) m_context->Update();
}

void RmlUiController::SetElementRml(Rml::Element* element, const std::string& rml, bool replayPointer) {
    if (!element) return;
    const bool prev = m_rebuildingUi;
    m_rebuildingUi = true;
    m_systemInterface.BeginCursorUpdate();
    element->SetInnerRML(rml);
    m_pointerReplayPending |= replayPointer;
    m_systemInterface.EndCursorUpdate();
    m_rebuildingUi = prev;
    m_renderDirty = true;
}

void RmlUiController::SetElementText(Rml::Element* element, const std::string& text) {
    if (!element) return;
    // Updating the single text node avoids reparsing RML and replacing child
    // DOM/geometry for a value-only change.
    if (element->GetNumChildren() == 1) {
        if (auto* textElement = dynamic_cast<Rml::ElementText*>(element->GetFirstChild())) {
            textElement->SetText(text);
            m_renderDirty = true;
            return;
        }
    }
    SetElementRml(element, Escape(text), false);
}

void RmlUiController::SetRootRml(const char* id, const std::string& rml) {
    // Root replacement is now reserved for structural UI changes. Theme selector
    // work is intentionally not performed here; telemetry/data refreshes update
    // persistent child elements instead of recreating the large root tree.
    if (std::string_view(id) == "settings-root") m_layoutDrag.CancelPreviewDrag();
    SetElementRml(Root(id), rml, true);
}

void RmlUiController::SnapshotState() {
    m_snap.accountSignedIn = m_accountClient && m_accountClient->IsSignedIn();
    if (!m_state) return;
    m_onboarding.model.ShowFirstMatchSaved(m_config.onboarding_checklist_pending && m_dbManager && m_dbManager->HasRecordedMatch());
    if (m_state->liveMatch) {
        auto liveSnap = m_state->liveMatch->GetSnapshot();
        if (liveSnap && liveSnap->version != m_lastGameVersion) {
            m_lastGameVersion = liveSnap->version;
            m_snap.live = std::move(liveSnap);
            if (m_snap.live->hideOverlaySequence > m_lastHideOverlaySequence) {
                m_lastHideOverlaySequence = m_snap.live->hideOverlaySequence;
                m_state->SetOverlayVisible(false);
            }
            const bool currentSummary = m_snap.live->summaryMatchGeneration == m_snap.live->activeMatchGeneration;
            if (m_snap.live->summarySequence > m_lastSummarySequence) {
                m_lastSummarySequence = m_snap.live->summarySequence;
                m_showMatchSummary = currentSummary;
            } else if (!currentSummary) {
                m_showMatchSummary = false;
            }
        }
    }
    m_state->ui.UpdateRankCategories(m_config, *m_snap.live);
    const auto& account = m_snap.live->myPrimaryId.empty() ? m_config.last_primary_id : m_snap.live->myPrimaryId;
    const bool accountChanged = m_snap.myPrimaryId != account;
    if (accountChanged) m_snap.myPrimaryId = account;

    const auto& graph = m_snap.live->sessionGraph;
    const bool projectionChanged = graph != m_snap.sessionGraph;
    database::ReadSnapshot<std::vector<SessionMatchSummary>> recent;
    if (m_dbManager) {
        recent = m_dbManager->RecentHistory(RecentMatchesKey::View{account, kPreviousGamesMaxLimit});
    }
    if (accountChanged || recent.revision != m_snap.recentMatchesRevision) {
        m_snap.recentMatchesRevision = recent.revision;
        m_snap.recentSavedMatches = recent.value ? *recent.value : std::vector<SessionMatchSummary>{};
        m_snap.recentSavedMatchesLoaded = static_cast<bool>(recent.value);
    }
    m_snap.showLifetimeGraph = m_state->ui.showLifetimeGraph;
    const auto& graphAccount = m_state->ui.graphAccount;
    const bool graphAccountChanged = m_snap.graphAccount != graphAccount;
    const uint64_t graphAccountsRevision = m_accountsService ? m_accountsService->Version() : 0;
    if (graphAccountChanged || m_snap.graphAccountsRevision != graphAccountsRevision) {
        m_snap.graphAccountsRevision = graphAccountsRevision;
        m_snap.graphAccount = graphAccount;
        m_snap.graphAccountLabel = graphAccount;
        if (m_accountsService && !graphAccount.empty()) {
            const auto canonical = TrackedAccounts::CanonicalPrimaryId(graphAccount);
            for (const auto& entry : m_accountsService->GetSnapshot().accounts) {
                if (entry.record.primaryId != canonical) continue;
                m_snap.graphAccountLabel = TrackedAccounts::DisplayLabel(entry.record);
                break;
            }
        }
    }
    if (projectionChanged || graphAccountChanged) {
        m_snap.sessionGraph = graph;
        ++m_lastHistoryVersion;
    }
    if (m_dbManager) {
        const auto& graphOwner = m_snap.graphAccount.empty() ? account : m_snap.graphAccount;
        const auto playlist = PlaylistMetadata::RatingModeFor(m_state->ui.graphMmrCategory).key;
        auto lifetime = m_dbManager->LifetimeHistory(LifetimeMmrKey::View{graphOwner, playlist});
        if (lifetime.revision != m_snap.lifetimeMmr.revision) {
            const auto count = lifetime.value ? static_cast<int>(lifetime.value->ratings.size()) : 0;
            m_state->ui.lifetimeGraphPointCount = count;
            m_snap.lifetimeMmr = std::move(lifetime);
        }
        if (!m_playerNotesRequested) {
            m_dbManager->AsyncLoadPlayerNotes();
            m_playerNotesRequested = true;
        }
        m_snap.accountStats = m_dbManager->AccountStatsModel().Use(m_snap.myPrimaryId);
        m_snap.detailedStatsSummary = m_dbManager->DetailedStatsSummaryModel().Use({});
    }
    SnapshotNotes();
}

void RmlUiController::RebuildVisibleUi(bool force, bool configChanged, std::optional<DashboardLayout::WidgetId> moved) {
    if (m_rebuildingUi) return;

    // A pointer release is not always delivered: switching out of second-monitor
    // mode makes the overlay click-through mid-click, and hiding the window
    // swallows WM_LBUTTONUP. Trust the physical button instead of waiting for a
    // message that will never arrive, or the hold below never lifts.
    if (m_pointerPressed && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0) m_pointerPressed = false;

    // The toast is purely time-based and lives in its own leaf root, so expiring
    // it is safe during an interaction and must not be gated behind the hold.
    if (!m_notices.empty()) {
        const auto now = SteadyNowMs();
        // the overlay can turn click-through under the pointer and leave a stale hover
        if (WantsInteraction())
            for (auto& notice : m_notices)
                if (notice.element && notice.element->IsPseudoClassSet("hover")) notice.untilMs = std::max(notice.untilMs, now + 1000);
        if (std::ranges::any_of(m_notices, [now](const Notice& notice) { return now >= notice.untilMs; })) RebuildToast();
    }

    {
        const AccountStatusSnapshot accountStatus = m_accountClient ? m_accountClient->GetStatus() : AccountStatusSnapshot{};
        if (accountStatus.version != m_lastAccountStatusVersion) {
            m_lastAccountStatusVersion = accountStatus.version;
            std::string signedOutReason;
            if (m_accountClient && m_accountClient->ConsumeSignedOutNotification(signedOutReason)) {
                m_sessionExpired = true;
                m_sessionExpiredPrompt = true;
                RebuildPromptRoot();
                m_renderDirty = true;
            } else if (m_sessionExpired && (accountStatus.state == AccountAuthState::SignedIn ||
                                            accountStatus.state == AccountAuthState::AwaitingApproval)) {
                m_sessionExpired = false;
                m_sessionExpiredPrompt = false;
                RebuildPromptRoot();
                m_renderDirty = true;
            }
            if (m_onboarding.IsVisible()) RefreshOnboarding();
            if (m_accountPromptPending) CheckAccountLinkPrompt();
        } else if (m_accountPromptPending) {
            CheckAccountLinkPrompt();
        }
    }
    if (m_onboarding.IsVisible() && m_state &&
        m_state->status->statsApiConnection.load(std::memory_order_relaxed) != m_onboardingConnection) {
        RefreshOnboarding();
    }
    // Do not replace DOM while a pointer target is active, but keep safe leaf
    // telemetry flowing. This preserves drag/click stability without freezing
    // live counters for the entire interaction. Structural versions remain
    // pending and are reconciled as soon as the interaction ends.
    if (m_layoutDrag.m_drag.kind != DragKind::None || (m_pointerPressed && !force)) {
        m_nextVisibilityWakeMs.reset();
        RefreshLiveUi(false);
        return;
    }
    force = force || m_dpiRebuildPending;
    m_dpiRebuildPending = false;
    m_deferredSelectRebuild = false;

    if (m_context && m_state && m_liveModel.RefreshGamemodeBreakdown(m_snap, m_config)) m_renderDirty = true;

    const int64_t nowMs = SteadyNowMs();
    const bool showMenu = m_state && m_state->ui.showMenu;
    const int64_t summaryEndMs = MatchSummaryEndMs(nowMs);
    const bool showSummary = summaryEndMs != 0;
    const bool dashboardEdit = m_state && m_state->ui.dashboardLayoutEditMode;
    const bool editMode = dashboardEdit;
    const auto visState = OverlayLayout::SnapshotVisibilityState(*m_snap.live, m_state && m_state->ui.showOverlay, editMode);

    m_nextVisibilityWakeMs.reset();
    if (!m_config.second_monitor_mode && !showMenu && !editMode) {
        m_nextVisibilityWakeMs = OverlayLayout::NextVisibilityChangeMs(m_config.overlay_layout, visState, nowMs);
        if (showSummary && m_config.show_match_summary && summaryEndMs > nowMs) {
            if (!m_nextVisibilityWakeMs.has_value() || summaryEndMs < *m_nextVisibilityWakeMs) {
                m_nextVisibilityWakeMs = summaryEndMs;
            }
        }
    }

    // Runtime state that changes the dashboard/overlay structure but is not part
    // of Config. Keep this intentionally tiny; telemetry versions do not belong
    // here and must never invalidate a large root. Hash it directly so the 10 Hz
    // reconciliation path does not allocate/build fingerprint strings.
    uint64_t runtimeStructuralHash = kFnvOffset;
    HashAppend(runtimeStructuralHash, static_cast<uint64_t>(dashboardEdit));
    HashAppend(runtimeStructuralHash, static_cast<uint64_t>(m_config.second_monitor_mode));
    HashAppend(runtimeStructuralHash, static_cast<uint64_t>((m_config.show_tournaments || (editMode && !m_config.second_monitor_mode)) && m_snap.accountSignedIn));
    if (m_state && m_config.second_monitor_mode) {
        HashAppend(runtimeStructuralHash, m_remoteConfig ? m_remoteConfig->Version() : 0);
        HashAppend(runtimeStructuralHash, static_cast<uint64_t>(m_proEntryVisible));
        const bool updateAvailable = m_state->status->updateAvailable.load(std::memory_order_relaxed);
        HashAppend(runtimeStructuralHash, static_cast<uint64_t>(updateAvailable));
        HashAppend(runtimeStructuralHash, static_cast<uint64_t>(m_state->ui.updateDownloading));
        HashAppend(runtimeStructuralHash, static_cast<uint64_t>(m_state->status->updateDownloadFailed.load(std::memory_order_relaxed)));
        if (updateAvailable) {
            std::lock_guard lock(m_state->status->updateMutex);
            HashAppend(runtimeStructuralHash, m_state->status->updateAvailableVersion);
        }
    }

    bool renderConfigChanged = force;
    if (force || configChanged) {
        uint64_t key = Config::RenderScalarHash(m_config);
        const auto append = [&]<class T>(T value) {
            if constexpr (std::is_same_v<T, float>)
                HashAppend(key, std::bit_cast<uint32_t>(value));
            else
                HashAppend(key, static_cast<uint64_t>(value));
        };
        for (const int percent : m_config.card_text_percent)
            append(percent);

        append(m_config.gamepad_expand);
        append(m_config.gamepad_expand_raw);
        append(m_config.gamepad_expand_raw_button);
        const auto& overlay = m_config.overlay_layout;
        append(overlay.widgetVisibility.size());
        for (const auto& [widget, visibility] : overlay.widgetVisibility) {
            append(widget);
            append(visibility.mode);
        }
        append(overlay.version);
        append(overlay.toolboxOpen);
        append(overlay.disabledWidgets.size());
        for (auto widget : overlay.disabledWidgets)
            append(widget);
        append(overlay.containers.size());
        for (const auto& container : overlay.containers) {
            HashAppend(key, container.id);
            append(container.x);
            append(container.y);
            append(container.w);
            append(container.h);
            append(container.alignRight);
            append(container.alignBottom);
            append(container.userPositioned);
            const auto& visibility = container.visibility;
            append(visibility.mode);
            append(visibility.event);
            append(visibility.seconds);
            append(visibility.alsoWhileKeyHeld);
            append(visibility.hideDuringReplay);
            append(container.widgets.size());
            for (auto widget : container.widgets)
                append(widget);
        }

        const auto& dashboard = m_config.dashboard_layout;
        append(dashboard.version);
        append(dashboard.leftColumnWeight);
        append(dashboard.widgets.size());
        for (const auto& widget : dashboard.widgets) {
            append(widget.id);
            append(widget.zone);
            append(widget.order);
            append(widget.height);
            append(widget.collapsed);
            append(widget.enabled);
        }
        renderConfigChanged = force || m_lastRenderConfigHash != key;
        m_lastRenderConfigHash = key;
    }

    const bool modeChanged = m_lastSecondMonitor != m_config.second_monitor_mode;
    const bool structuralDirty = force || renderConfigChanged || modeChanged ||
                                 m_lastRuntimeStructuralHash != runtimeStructuralHash;

    const bool reorderOnly = moved && m_config.second_monitor_mode && !editMode && !force && !modeChanged &&
                             !m_onboarding.IsVisible() && m_lastRuntimeStructuralHash == runtimeStructuralHash;
    bool rebuiltMainStructure = false;
    if (reorderOnly) {
        RepositionDashboardWidget(*moved);
    } else if (structuralDirty) {
        if (m_onboarding.IsVisible()) {
            SetRootRml("dashboard-root", "");
            SetRootRml("overlay-root", "");
        } else if (m_config.second_monitor_mode) {
            if (modeChanged || force) SetRootRml("overlay-root", "");
            RebuildDashboard();
        } else {
            if (modeChanged || force) SetRootRml("dashboard-root", "");
            RebuildOverlay();
        }
        rebuiltMainStructure = true;

        m_lastSecondMonitor = m_config.second_monitor_mode;
        m_lastRuntimeStructuralHash = runtimeStructuralHash;
    } else if (!m_config.second_monitor_mode && !m_onboarding.IsVisible()) {
        RefreshOverlayCards(visState, nowMs, false);
        RefreshSessionView();
        RefreshMatchSummary();
        if (m_lastShowMenu != showMenu && m_document) {
            auto* overlay = Root("overlay-root");
            for (auto* card = overlay->GetFirstChild(); card; card = card->GetNextSibling()) {
                if (card->IsClassSet("overlay-card") && !editMode) {
                    card->SetClass("interactive", showMenu);
                    if (showMenu)
                        card->SetAttribute("data-action", "overlay-drag");
                    else
                        card->RemoveAttribute("data-action");
                } else if (card->GetId() == "session-slot") {
                    if (auto* session = card->GetFirstChild())
                        session->SetClass("floating-card-movable", WantsInteraction());
                } else if (card->GetId() == "summary-slot" && m_summaryKey) {
                    card->SetClass("summary-arriving", false);
                    SetElementRml(card, RenderMatchSummary());
                }
            }
        }
    }

    // Settings has its own narrow invalidation path. It is never tied to
    // game.version, match counters, or the dashboard render cadence.
    if (showMenu) {
        if (!m_lastShowMenu && m_document) m_settingsMotion.Enter(*Root("settings-root"));
        const auto hash = SettingsHash(force || configChanged);
        if (force || !m_lastShowMenu || m_lastSettingsHash != hash || m_deferredSettingsRefresh)
            RebuildSettings(hash);
        else if (moved)
            RefreshLayoutPreview(*moved);
        else if (configChanged)
            RebuildSettings(hash);
    } else if (m_lastShowMenu) {
        m_searchSelection = -1;
        m_settingsSearch.clear();
        m_openSettingsGroups.clear();
        auto* settings = Root("settings-root");
        if (!settings || !settings->GetFirstChild() || editMode || m_settingsPage == SettingsPage::Replays || !m_settingsMotion.Leave(*settings))
            SetRootRml("settings-root", "");
        m_renderDirty = true;
        m_lastSettingsHash = 0;
        m_hasSettingsRosterHash = false;
        m_lastSettingsRosterMetadataVersion = std::numeric_limits<uint64_t>::max();
    }

    ObserveDashboardMatchEnd(showSummary);
    m_lastShowMenu = showMenu;
    m_lastLayoutEdit = editMode;

    RefreshLiveUi(true, rebuiltMainStructure);
    RefreshTournaments(rebuiltMainStructure || (renderConfigChanged && !reorderOnly));
}

uint64_t RmlUiController::SettingsHash(bool refreshRoster) {
    uint64_t settingsHash = kFnvOffset;
    HashAppend(settingsHash, static_cast<uint64_t>(m_settingsPage));
    HashAppend(settingsHash, static_cast<uint64_t>(Config::GetSaveState()));
    HashAppend(settingsHash, static_cast<uint64_t>(m_config.onboarding_checklist_pending));
    HashAppend(settingsHash, static_cast<uint64_t>(m_onboarding.model.FirstMatchSaved()));
    HashAppend(settingsHash, m_settingsSearch);
    HashAppend(settingsHash, static_cast<uint64_t>(m_config.motion_level));
    HashAppend(settingsHash, static_cast<uint64_t>(m_config.compact_dashboard));
    HashAppend(settingsHash, static_cast<uint64_t>(m_config.raised_cards));
    HashAppend(settingsHash, static_cast<uint64_t>(m_inputCaptureService.ActiveTarget()));
    HashAppend(settingsHash, static_cast<uint64_t>(m_showBallchasingToken));
    HashAppend(settingsHash, m_accountClient ? m_accountClient->GetStatus().version : 0);
    HashAppend(settingsHash, static_cast<uint64_t>(m_onboarding.model.ShowFallback()));
    HashAppend(settingsHash, static_cast<uint64_t>(m_confirmReplayUploads));
    HashAppend(settingsHash, m_remoteConfig ? m_remoteConfig->Version() : 0);
    HashAppend(settingsHash, (m_tournamentService && m_tournamentService->Snapshot()) ? m_tournamentService->Snapshot()->version : 0);
    HashAppend(settingsHash, static_cast<uint64_t>(m_confirmDeleteHistory));
    HashAppend(settingsHash, static_cast<uint64_t>(m_confirmRotateKey));
    HashAppend(settingsHash, static_cast<uint64_t>(m_confirmRestore.has_value()));
    HashAppend(settingsHash, m_themeEditor.m_editColorKey);
    HashAppend(settingsHash, static_cast<uint64_t>(m_themeEditor.Pending() || !m_themeEditor.m_invalidColors.empty()));
    HashAppend(settingsHash, m_statsApiPathError);
    if (m_state) {
        HashAppend(settingsHash, static_cast<uint64_t>(m_state->status->updateChecked.load(std::memory_order_relaxed)));
        const bool updateAvailable = m_state->status->updateAvailable.load(std::memory_order_relaxed);
        HashAppend(settingsHash, static_cast<uint64_t>(updateAvailable));
        HashAppend(settingsHash, static_cast<uint64_t>(m_state->ui.updateDownloading));
        HashAppend(settingsHash, static_cast<uint64_t>(m_state->status->updateDownloadFailed.load(std::memory_order_relaxed)));
        const bool controllerConnected = m_state->ui.controllerConnected;
        HashAppend(settingsHash, static_cast<uint64_t>(controllerConnected));
        HashAppend(settingsHash, static_cast<uint64_t>(m_state->ui.controllerIsGameController));
        if (m_settingsPage == SettingsPage::Controls) {
            HashAppend(settingsHash, m_state->ui.controllerRevision);
            HashAppend(settingsHash, static_cast<uint64_t>(m_state->ui.globalShortcutUnavailable));
        }
        const bool capturing = m_inputCaptureService.IsCapturing();
        if (capturing)
            HashAppend(settingsHash, static_cast<uint64_t>(static_cast<int64_t>(m_state->ui.lastKeyboardKeyPressed)));
        if (capturing || (controllerConnected && m_settingsPage == SettingsPage::Controls)) {
            HashAppend(settingsHash, static_cast<uint64_t>(static_cast<int64_t>(m_state->status->lastControllerButtonPressed.load())));
            HashAppend(settingsHash, static_cast<uint64_t>(static_cast<int64_t>(m_state->status->lastRawControllerButtonPressed.load())));
        }
        if (updateAvailable) {
            std::lock_guard lock(m_state->status->updateMutex);
            HashAppend(settingsHash, m_state->status->updateAvailableVersion);
        }
        if (controllerConnected) {
            HashAppend(settingsHash, m_state->ui.controllerDebugName);
        }
        if (m_settingsPage == SettingsPage::Troubleshooting || m_config.onboarding_checklist_pending) {
            HashAppend(settingsHash, static_cast<uint64_t>(m_state->status->statsApiChecked.load(std::memory_order_relaxed)));
            HashAppend(settingsHash, static_cast<uint64_t>(m_state->status->statsApiConnection.load(std::memory_order_relaxed)));
            if (m_settingsPage == SettingsPage::Troubleshooting)
                HashAppend(settingsHash, static_cast<uint64_t>(m_state->status->statsApiLastEventUnix.load(std::memory_order_relaxed) / 60));
            std::lock_guard lock(m_state->status->statsApiMutex);
            const auto& result = m_state->status->statsApiResult;
            HashAppend(settingsHash, static_cast<uint64_t>(result.status));
            HashAppend(settingsHash, result.path);
            HashAppend(settingsHash, result.launcher);
            HashAppend(settingsHash, result.runningPath);
            for (const auto& install : result.installations) {
                HashAppend(settingsHash, install.launcher);
                HashAppend(settingsHash, install.path);
            }
            HashAppend(settingsHash, static_cast<uint64_t>(result.repair));
            HashAppend(settingsHash, static_cast<uint64_t>(static_cast<int64_t>(result.expectedPort)));
            HashAppend(settingsHash, static_cast<uint64_t>(static_cast<int64_t>(result.actualPort)));
            HashAppend(settingsHash, static_cast<uint64_t>(std::bit_cast<uint32_t>(result.packetSendRate)));
            HashAppend(settingsHash, static_cast<uint64_t>(result.rlRunning));
        }
    }
    if (m_settingsPage == SettingsPage::Streaming && m_state) {
        HashAppend(settingsHash, static_cast<uint64_t>(Streaming::ServerState(*m_state->status, m_config)));
    }
    if (m_settingsPage == SettingsPage::DataSupport) {
        HashAppend(settingsHash, m_snap.detailedStatsSummary.revision);
        HashAppend(settingsHash, static_cast<uint64_t>(m_backgroundTaskService.IsRunning()));
        HashAppend(settingsHash, static_cast<uint64_t>(m_backups.has_value()));
    }
    if (m_settingsPage == SettingsPage::Replays && m_state) {
        if (m_inputCaptureService.ActiveTarget() == BindCaptureTarget::KeySaveReplay)
            HashAppend(settingsHash, m_state->ui.shortcutError);
        HashAppend(settingsHash, m_state->status->replayUploadVersion.load(std::memory_order_relaxed));
        HashAppend(settingsHash, static_cast<uint64_t>(m_state->status->ballchasingTokenRejected.load(std::memory_order_relaxed)));
        HashAppend(settingsHash, static_cast<uint64_t>(m_state->status->replaySaveMissedKey.load(std::memory_order_relaxed)));
    }
    if (m_settingsPage == SettingsPage::Accounts || m_settingsPage == SettingsPage::Ranks) {
        HashAppend(settingsHash, m_accountsService ? m_accountsService->Version() : 0);
        // Only inspect rank/identity fields when their metadata may have changed.
        if (refreshRoster || !m_hasSettingsRosterHash ||
            m_lastSettingsRosterMetadataVersion != m_snap.live->rosterMetadataVersion ||
            m_lastSettingsRosterPage != m_settingsPage) {
            uint64_t rosterHash = kFnvOffset;
            HashAppend(rosterHash, static_cast<uint64_t>(m_settingsPage));
            HashAppend(rosterHash, static_cast<uint64_t>(m_snap.live->roster.size()));
            uint64_t membersHash = 0;
            for (const auto& [id, player] : m_snap.live->roster) {
                uint64_t playerHash = kFnvOffset;
                HashAppend(playerHash, id);
                HashAppend(playerHash, player.name);
                HashAppend(playerHash, static_cast<uint64_t>(player.fetched));
                HashAppend(playerHash, static_cast<uint64_t>(static_cast<int64_t>(player.mmr)));
                HashAppend(playerHash, player.rankTier);
                if (m_settingsPage == SettingsPage::Ranks) {
                    for (auto category : MmrCategories(false, m_config.show_extra_playlists)) {
                        const std::string key = MmrCategoryToString(category);
                        HashAppend(playerHash, key);
                        const auto mmrIt = player.playlists.find(key);
                        const auto tierIt = player.playlistTiers.find(key);
                        const auto matchesIt = player.playlistMatches.find(key);
                        HashAppend(playerHash, static_cast<uint64_t>(static_cast<int64_t>(mmrIt == player.playlists.end() ? 0 : mmrIt->second)));
                        if (tierIt != player.playlistTiers.end())
                            HashAppend(playerHash, tierIt->second);
                        else
                            HashAppend(playerHash, std::string_view{});
                        HashAppend(playerHash, static_cast<uint64_t>(static_cast<int64_t>(matchesIt == player.playlistMatches.end() ? 0 : matchesIt->second)));
                    }
                }
                membersHash ^= AvalancheHash(playerHash);
            }
            HashAppend(rosterHash, membersHash);
            m_lastSettingsRosterHash = rosterHash;
            m_hasSettingsRosterHash = true;
            m_lastSettingsRosterMetadataVersion = m_snap.live->rosterMetadataVersion;
            m_lastSettingsRosterPage = m_settingsPage;
        }
        HashAppend(settingsHash, m_lastSettingsRosterHash);
    }
    return settingsHash;
}

float RmlUiController::DashboardGraphScale() const {
    if (!m_config.second_monitor_mode || m_config.compact_dashboard) return 1.f;
    const float heightDp = m_height / (m_dpiScale * m_appliedUiScale);
    // Half height at 720dp, full height at 920dp. Saved graph sizes stay in full-height units.
    return std::clamp(0.5f + (heightDp - 720.f) / 400.f, 0.5f, 1.f);
}

void RmlUiController::RefreshMmrGraph() {
    if (m_state && m_liveModel.RefreshMmrGraph(m_snap, m_config, m_state->ui.graphMmrCategory, m_state->ui.graphOffset, DashboardGraphScale())) {
        m_renderDirty = true;
        m_pointerReplayPending = true;
    }
}

void RmlUiController::RefreshLiveUi(bool allowStructural, bool rebuiltMainStructure) {
    if (!m_state) return;
    if (allowStructural) RefreshMmrGraph();
    if (!Root("app")) return;

    if (allowStructural) {
        const bool rankChanged = m_liveModel.RefreshRankWidgets(m_snap, m_config, m_state->ui.rosterMmrCategory,
                                                                m_state->ui.rankProgressMmrCategory, m_sessionExpired, UiMotion::Full(m_context));
        const bool previousGamesChanged = m_liveModel.RefreshPreviousGames(m_snap, std::max(m_config.previous_games_limit, m_previousGamesFit), m_lastHistoryVersion);
        const bool streaksChanged = m_liveModel.RefreshStreaksStats(m_snap, m_config.show_longest_loss_streak);
        if (rankChanged || previousGamesChanged || streaksChanged) m_renderDirty = true;
    }

    const auto connection = m_state->status->statsApiConnection.load(std::memory_order_relaxed);
    if (rebuiltMainStructure || m_lastLeafGameVersion != m_lastGameVersion || connection != m_dashboardConnection) {
        m_dashboardConnection = connection;
        if (m_liveModel.Refresh(m_snap.live, m_config, connection)) m_renderDirty = true;
        m_lastLeafGameVersion = m_lastGameVersion;
    }
}

std::string RmlUiController::FormatDemoKd(int demos, int demoed) {
    if (demos <= 0 && demoed <= 0) return DisplayText::kNoValue;
    return FormatNumber(static_cast<float>(demos) / static_cast<float>(std::max(demoed, 1)), 2);
}

const char* RmlUiController::DemoKdClass(int demos, int demoed) {
    if (demos <= 0 && demoed <= 0) return "muted";
    const float ratio = demoed <= 0 ? (demos > 0 ? static_cast<float>(demos) : 0.0f)
                                    : (static_cast<float>(demos) / static_cast<float>(demoed));
    if (ratio > 1.0f) return "win";
    if (ratio < 1.0f) return "loss";
    return "muted";
}

bool RmlUiController::ValidateStatsApiPath(std::string input, std::string& normalized, std::string& error) {
    const size_t first = input.find_first_not_of(" \t\r\n");
    const size_t last = input.find_last_not_of(" \t\r\n");
    normalized = (first == std::string::npos || last == std::string::npos)
                     ? std::string{}
                     : input.substr(first, last - first + 1);
    error.clear();
    if (normalized.empty()) return true;

    const std::filesystem::path path(normalized);
    if (!StatsApiIni::IsStatsApiFileName(path)) {
        error = "Choose TAStatsAPI.ini or DefaultStatsAPI.ini.";
        return false;
    }
    if (!std::filesystem::exists(path)) {
        error = "File does not exist.";
        return false;
    }
    if (!std::filesystem::exists(path.parent_path())) {
        error = "Parent directory does not exist.";
        return false;
    }
    return true;
}

const char* RmlUiController::SettingsPageName(SettingsPage page) {
    switch (page) {
    case SettingsPage::Display:
        return "Quick setup";
    case SettingsPage::Reminders:
        return "Reminders";
    case SettingsPage::Appearance:
        return "Appearance";
    case SettingsPage::Controls:
        return "Controls";
    case SettingsPage::Accounts:
        return "Accounts";
    case SettingsPage::DataSupport:
        return "Data & privacy";
    case SettingsPage::Cards:
        return "Cards & layout";
    case SettingsPage::Statistics:
        return "Statistics";
    case SettingsPage::Ranks:
        return "Ranks & MMR";
    case SettingsPage::Replays:
        return "Replays";
    case SettingsPage::Troubleshooting:
        return "Troubleshooting";
    case SettingsPage::Formatting:
        return "Units & formatting";
    case SettingsPage::Streaming:
        return "Streaming";
    case SettingsPage::More:
        return "More settings";
    case SettingsPage::Count:
        break;
    }
    return "Display";
}

const char* RmlUiController::ZoneName(DashboardLayout::Zone zone) {
    switch (zone) {
    case DashboardLayout::Zone::Left:
        return "left";
    case DashboardLayout::Zone::Right:
        return "right";
    case DashboardLayout::Zone::Bottom:
        return "bottom";
    case DashboardLayout::Zone::Hidden:
        return "hidden";
    case DashboardLayout::Zone::Top:
        return "top";
    }
    return "left";
}

database::ReadSnapshot<std::vector<SeasonSummary>> RmlUiController::RefreshSeasonSummaries() {
    if (!m_dbManager) return {};
    const auto& account = m_snap.myPrimaryId.empty() ? m_config.last_primary_id : m_snap.myPrimaryId;
    return m_dbManager->SeasonSummariesModel().Use(account);
}

void RmlUiController::RefreshTournaments(bool force) {
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    const auto summaries = RefreshSeasonSummaries();
    const auto* current = summaries.value ? TournamentUi::CurrentSeason(*summaries.value, now) : nullptr;
    if (current ? !m_currentSeason || *current != *m_currentSeason : m_currentSeason.has_value()) {
        if (current)
            m_currentSeason = *current;
        else
            m_currentSeason.reset();
        force = true;
    }
    if (m_currentSeason && !m_onboarding.IsVisible()) {
        const auto& season = *m_currentSeason;
        const int previous = m_config.season_recap_last_seen;
        if (previous == 0 || (!m_config.show_season_recap && season.season > previous)) {
            m_config.season_recap_last_seen = season.season;
            Config::Update([number = season.season](ConfigData& c) { c.season_recap_last_seen = number; }, false);
            Config::RequestSave();
        } else if (TournamentUi::ShouldShowSeasonRecap(previous, season.season, m_config.show_season_recap, m_snap.live->inMatch) &&
                   !m_insights.IsVisible() && !m_proPanel.IsVisible() && !m_history.IsVisible() && !m_accounts.IsVisible()) {
            m_seasonRecapSelection = previous;
            m_config.season_recap_last_seen = season.season;
            Config::Update([number = season.season](ConfigData& c) { c.season_recap_last_seen = number; }, false);
            Config::RequestSave();
            ShowInsights(InsightsView::Tab::Season, false);
        }
        const time_t clock = static_cast<time_t>(now);
        tm local{};
        char date[16]{};
        if (localtime_s(&local, &clock) == 0) std::strftime(date, sizeof(date), "%Y-%m-%d", &local);
        if (season.endsAt > season.startsAt &&
            TournamentUi::ShouldRemindSeason(season.endsAt, now, m_config.season_reminder_days, m_snap.live->inMatch,
                                             date, m_config.season_reminder_last_day)) {
            int rewardLevel = -1;
            int rewardWins = -1;
            const std::string primary = EffectivePrimaryId();
            if (m_accountsService && m_config.season_reward_reminders && !primary.empty()) {
                const auto accounts = m_accountsService->GetSnapshot();
                for (const auto& account : accounts.accounts) {
                    const auto& reward = account.record.seasonRewards;
                    if (account.record.primaryId == primary && reward && reward->season == season.season) {
                        rewardLevel = reward->level;
                        rewardWins = reward->wins;
                        break;
                    }
                }
            }
            ShowToast(TournamentUi::SeasonReminderText(season, now, rewardLevel, rewardWins, m_config.season_reward_reminders), Toast::Event, "Season");
            m_config.season_reminder_last_day = date;
            Config::Update([day = std::string(date)](ConfigData& c) { c.season_reminder_last_day = day; }, false);
            Config::RequestSave();
        }
    }
    static const auto emptySchedule = std::make_shared<const Tournaments::ScheduleSnapshot>();
    const auto snapshot = m_tournamentService ? m_tournamentService->Snapshot() : emptySchedule;
    const bool enabled = m_accountClient && m_accountClient->IsSignedIn();
    const auto live = m_state ? m_state->liveMatch->GetSnapshot() : nullptr;
    const bool officialMatch = live && live->inMatch && !live->inReplay &&
                               live->playlistId == Tournaments::kOfficialTournamentPlaylist && !live->localPlayerWasSpectator;
    const bool possibleTournament = officialMatch || (live && live->inMatch && !live->inReplay && live->playlistId == -1);
    if (m_tournamentPlayer != m_snap.myPrimaryId) {
        m_tournamentPlayer = m_snap.myPrimaryId;
        m_tournamentReminder = {};
        m_lastTournamentWinAt = 0;
        m_tournamentAdvancedSlot = 0;
    }
    m_tournamentReminder.Observe(now, m_state && !m_tournamentPlayer.empty() && m_state->status->statsApiConnection.load(std::memory_order_relaxed) != StatsApiConfig::Connection::Disconnected, officialMatch,
                                 officialMatch ? std::string_view(live->matchGuid) : std::string_view{});
    if (officialMatch && live->matchFinalized && live->localPlayerWasActive &&
        (live->matchSummaryMyTeam == 0 || live->matchSummaryMyTeam == 1) &&
        live->matchSummaryMyTeam == live->matchSummaryWinnerTeam)
        m_lastTournamentWinAt = now;

    const int leadMinutes = m_config.tournament_reminder_minutes;
    if (enabled && !m_onboarding.IsVisible() && leadMinutes > 0 &&
        (snapshot->status == Tournaments::ScheduleStatus::Ready || snapshot->status == Tournaments::ScheduleStatus::Loading)) {
        auto remind = [&](Tournaments::ScheduledEvent event, Tournaments::BracketResult result) {
            if (!m_tournamentReminder.ShouldFire(event, now, leadMinutes, result)) return;
            if (m_config.second_monitor_mode && m_config.tournament_sound_cue)
                PlaySoundW(L"TOURNAMENT_NOTIFICATION", GetModuleHandleW(nullptr), SND_RESOURCE | SND_ASYNC | SND_NODEFAULT);
            if (event.secondChance || !m_config.second_monitor_mode) {
                const auto title = event.secondChance ? event.slot->title + " Second Chance" : event.Title();
                ShowToast(title + (m_snap.live->inMatch ? " in " : " starts in ") + TournamentUi::Countdown(event.Start() - now), Toast::Event,
                          m_snap.live->inMatch ? "" : "Tournament", m_snap.live->inMatch);
            }
        };
        bool checkHistory = m_dbManager && !m_tournamentPlayer.empty() && !possibleTournament;
        const int64_t horizon = now + static_cast<int64_t>(leadMinutes) * 60;
        for (const auto& slot : snapshot->slots) {
            if (slot.startUnix > horizon) break;
            if (m_config.tournament_reminder_standard_only && !slot.standard) continue;
            if (slot.startUnix > now) {
                remind({&slot}, Tournaments::BracketResult::Unknown);
            } else if (checkHistory && m_lastTournamentWinAt < slot.startUnix &&
                       m_tournamentAdvancedSlot != slot.startUnix &&
                       m_tournamentReminder.SecondChanceDue(slot, now, leadMinutes)) {
                const auto observed = m_tournamentReminder.ObservedMatchSince(slot.startUnix);
                if (observed && observed->empty()) continue;
                checkHistory = false;
                const auto bracket = m_dbManager->TournamentBracketModel().Use(TournamentBracketKey::View{
                    m_tournamentPlayer, slot.startUnix, slot.secondChance->startUnix, observed.value_or(std::string_view{})});
                const auto result = bracket.state == database::ReadState::Ready ? *bracket.value : Tournaments::BracketResult::Unknown;
                if (result == Tournaments::BracketResult::Advanced) m_tournamentAdvancedSlot = slot.startUnix;
                remind({&slot, &*slot.secondChance}, result);
            }
        }
    }
    if (enabled || (m_dbManager && (m_config.show_season_countdown || m_config.season_reminder_days > 0 || m_config.show_season_recap))) {
        const int64_t wake = SteadyNowMs() + (60 - now % 60) * 1000;
        if (!m_nextVisibilityWakeMs || wake < *m_nextVisibilityWakeMs) m_nextVisibilityWakeMs = wake;
    }
    if (!force && m_tournamentVersion == snapshot->version && m_tournamentMinute == now / 60) return;
    m_tournamentVersion = snapshot->version;
    m_tournamentMinute = now / 60;
    if (auto* root = Root("tournament-topbar-root"))
        SetElementRml(root, enabled && m_config.show_tournaments ? TournamentUi::RenderTopbar(*snapshot, now, m_config.tournament_reminder_standard_only, m_config.tournament_reminder_minutes) : "", false);
    if (auto* root = Root("season-topbar-root"))
        SetElementRml(root, m_config.show_season_countdown && m_currentSeason ? TournamentUi::RenderSeasonChip(*m_currentSeason, now) : "", false);
    if (auto* app = Root("app")) {
        Rml::ElementList widgets;
        app->GetElementsByClassName(widgets, "live-widget");
        for (auto* widget : widgets) {
            if (Attribute(widget, "data-live-widget") == "tournaments") {
                const std::string tournament = enabled ? TournamentUi::RenderWidget(*snapshot, now) : "";
                SetElementRml(widget, tournament, false);
            }
        }
    }
}

bool RmlUiController::PlaySessionChanges() {
    const auto changes = m_liveModel.TakeNumberChanges();
    const int games = m_liveModel.TakeNewGames();
    const auto& live = *m_snap.live;
    const bool sameAccount = std::exchange(m_numbersAccount, m_snap.myPrimaryId) == m_snap.myPrimaryId;
    // Nothing moves during play, on a reset, or while a saved session loads at launch.
    const bool allowed = UiMotion::Full(m_context) && sameAccount && m_lastSummarySequence > 0 && (!live.inMatch || live.matchFinalized);
    if (allowed && games > 0) SlideNewGames(*m_document, games);
    if (allowed && live.sessionTotals.wins + live.sessionTotals.losses > 0) m_numberMotion.Start(*m_document, changes);
    return m_numberMotion.Advance(m_context) || (allowed && games > 0);
}

bool RmlUiController::FitPreviousGames() {
    if (m_state && m_state->ui.dashboardLayoutEditMode) return false;
    auto* content = m_config.second_monitor_mode ? Root("dashboard-content") : nullptr;
    auto* list = content ? content->QuerySelector(".previous-games-list") : nullptr;
    auto* column = list && list->IsVisible(true) ? list->Closest(".dashboard-column") : nullptr;
    int fit = 0;
    Rml::ElementList rows;
    if (column) list->QuerySelectorAll(rows, ".match-data");
    if (rows.size() > 1) {
        const auto bottom = [](Rml::Element* element) { return element->GetAbsoluteTop() + element->GetOffsetHeight(); };
        auto* columns = column->GetParentNode();
        float target = content->GetAbsoluteTop() + content->GetClientHeight() - content->GetBox().GetEdge(Rml::BoxArea::Padding, Rml::BoxEdge::Bottom) - content->GetScrollTop();
        for (auto* below = columns->GetNextSibling(); below; below = below->GetNextSibling())
            target -= below->GetOffsetHeight();
        bool stacked = false;
        for (int i = 0; i < columns->GetNumChildren(); ++i) {
            auto* other = columns->GetChild(i);
            stacked |= std::abs(other->GetAbsoluteTop() - column->GetAbsoluteTop()) > 1.f;
            if (other != column) target = std::max(target, bottom(other));
        }
        const float pitch = rows[1]->GetAbsoluteTop() - rows[0]->GetAbsoluteTop();
        if (!stacked && pitch > 0.f) {
            fit = static_cast<int>(rows.size()) + static_cast<int>(std::floor((target - bottom(column)) / pitch));
            fit = std::clamp(fit, 0, std::min(kPreviousGamesMaxLimit, static_cast<int>(m_snap.recentSavedMatches.size())));
        }
    }
    m_previousGamesFit = fit;
    const bool changed = m_liveModel.RefreshPreviousGames(m_snap, std::max(m_config.previous_games_limit, fit), m_lastHistoryVersion);
    m_pointerReplayPending |= changed;
    return changed;
}

void RmlUiController::RebuildToast() {
    const auto now = SteadyNowMs();
    const bool stack = UiMotion::Full(m_context) && !m_snap.live->inMatch && !m_notices.empty() && !m_notices.front().compact;
    auto* root = m_toastDocument ? m_toastDocument->GetElementById("toast-root") : nullptr;
    size_t kept = 0;
    std::erase_if(m_notices, [&](Notice& notice) {
        const bool expired = now >= notice.untilMs;
        if (expired || kept == (stack ? 3u : 1u)) {
            if (root && notice.element && !(expired && m_toastExit.Start(*notice.element.get()))) root->RemoveChild(notice.element.get());
            return true;
        }
        ++kept;
        if (notice.element) {
            if (stack) notice.oldTop = notice.element->GetAbsoluteTop();
        } else if (root) {
            auto item = m_toastDocument->CreateElement("div");
            item->SetClass("toast-item", true);
            item->SetInnerRML(ToastRml(notice));
            notice.element = root->InsertBefore(std::move(item), root->GetFirstChild())->GetObserverPtr();
        }
        return false;
    });
    if (root) root->SetClass("stacked", stack);
    m_noticeReflow = stack;
    m_renderDirty = true;
}

std::string RmlUiController::ToastRml(const Notice& notice) {
    const char* kind = "";
    std::string icon;
    switch (notice.kind) {
    case Toast::Success:
        kind = "success";
        icon = "<div class='toast-tick'><div class='toast-tick-short'/><div class='toast-tick-long'/></div>";
        break;
    case Toast::Info:
        kind = "info";
        icon = "<span>i</span>";
        break;
    case Toast::Error:
        kind = "error";
        icon = "<span>!</span>";
        break;
    case Toast::Event:
        kind = "event";
        icon = "<img src='res://images/Logo.png'/>";
        break;
    }
    std::string html = std::string("<div class='toast ") + kind + (notice.compact ? " compact" : "") + "' data-action='toast-dismiss'><div class='toast-icon'>" +
                       icon + "</div><div class='toast-body'>";
    if (!notice.title.empty()) html += "<div class='toast-title'>" + Escape(notice.title) + "</div>";
    html += "<div class='toast-text'>" + Escape(notice.message) + "</div></div><div class='toast-count'></div>";
    if (notice.undo) html += "<button class='toast-undo' data-action='toast-undo'>Undo</button>";
    return html + "<div class='toast-close'>\xC3\x97</div></div>";
}

void RmlUiController::DismissToast(Rml::Element* toast) {
    const auto notice = std::ranges::find_if(m_notices, [&](const Notice& n) { return n.element && n.element.get() == toast->GetParentNode(); });
    if (notice == m_notices.end()) return;
    notice->untilMs = 0;
    RebuildToast();
}

void RmlUiController::ShowToast(std::string message, Toast kind, std::string title, bool compact) {
    const auto until = SteadyNowMs() + (compact ? 3000 : kind == Toast::Error ? 8000
                                                                              : 5000);
    if (!m_notices.empty()) {
        if (auto& last = m_notices.front(); last.message == message && last.title == title && last.kind == kind && last.compact == compact && !last.undo) {
            last.untilMs = until;
            ++last.count;
            if (last.element) {
                last.element->QuerySelector(".toast-count")->SetInnerRML("\xC3\x97" + std::to_string(last.count));
                UiMotion::Scale(*last.element->QuerySelector(".toast-icon"), 0.7f, 0.7f, 0.18f);
            }
            m_renderDirty = true;
            return;
        }
    }
    if (compact || m_snap.live->inMatch || !UiMotion::Full(m_context)) m_toastExit.Clear();
    m_notices.insert(m_notices.begin(), Notice{std::move(message), std::move(title), until, kind, compact});
    RebuildToast();
}

void RmlUiController::ShowUndoToast(std::string message, std::function<void()> undo) {
    // an earlier undo would bring back a state that no longer matches the screen
    for (auto& notice : m_notices)
        if (notice.undo) notice.untilMs = 0;
    m_notices.insert(m_notices.begin(), Notice{std::move(message), "", SteadyNowMs() + 10000, Toast::Success, false});
    m_notices.front().undo = std::move(undo);
    RebuildToast();
}

bool RmlUiController::UndoToast(Rml::Element* button) {
    const auto notice = std::ranges::find_if(m_notices, [&](const Notice& n) {
        return n.undo && (!button || (n.element && button->Closest(".toast-item") == n.element.get()));
    });
    if (notice == m_notices.end()) return false;
    const auto undo = std::move(notice->undo);
    notice->undo = nullptr;
    notice->untilMs = 0;
    RebuildToast();
    undo();
    return true;
}

void RmlUiController::ShowStartupNotices() {
    if (!m_state || m_state->ui.startupNotices.empty()) return;
    for (auto& notice : std::exchange(m_state->ui.startupNotices, {})) {
        ShowToast(std::move(notice.text), notice.error ? Toast::Error : Toast::Success);
        if (notice.error) m_notices.front().untilMs = SteadyNowMs() + 30000;
    }
}

void RmlUiController::WatchUnsavedMatches() {
    if (!m_dbManager || !m_toastDocument) return;
    const bool unsaved = m_dbManager->UnsavedMatchCount() > 0;
    if (unsaved == m_storageWarningVisible) return;
    auto* root = m_toastDocument->GetElementById("toast-root");
    if (unsaved) {
        auto item = m_toastDocument->CreateElement("div");
        item->SetId("storage-warning");
        item->SetClass("toast-item", true);
        item->SetInnerRML("<div class='toast error compact' style='pointer-events:none'>"
                          "<div class='toast-icon'>!</div><div class='toast-body'><div class='toast-text'>"
                          "Match changes haven't saved. Check free space and keep OmniStats open while it retries."
                          "</div></div></div>");
        root->AppendChild(std::move(item));
    } else {
        root->RemoveChild(m_toastDocument->GetElementById("storage-warning"));
        if (!m_historyDeleteInProgress) ShowToast("Match history is up to date.");
    }
    m_storageWarningVisible = unsaved;
    m_renderDirty = true;
}

std::string RmlUiController::ControlValue(Rml::Element* target) const {
    if (!target) return {};
    if (auto* control = dynamic_cast<Rml::ElementFormControl*>(target)) return control->GetValue().c_str();
    return Attribute(target, "value");
}

bool RmlUiController::EventChecked(Rml::Event& event, Rml::Element* target) const {
    return event.GetParameter<bool>("checked", target && target->HasAttribute("checked"));
}

void RmlUiController::FinishDatabaseMerge(const DbMergeResult& result) {
    if (!result.success) {
        ShowToast("Couldn't merge the database: " + (result.error.empty() ? std::string("unknown error.") : result.error), Toast::Error);
        return;
    }
    const std::string alreadyThere = result.matchesSkipped > 0
                                         ? " " + std::to_string(result.matchesSkipped) + " were already in your history."
                                         : std::string();
    if (result.matchesImported > 0) {
        ShowToast("Merged " + std::to_string(result.matchesImported) +
                  (result.matchesImported == 1 ? " match." : " matches.") + alreadyThere);
    } else {
        ShowToast("No new matches to merge." + alreadyThere, Toast::Info);
    }
    SnapshotState();
    RebuildSettings();
    RebuildVisibleUi(true);
}

void RmlUiController::RestoreBackup() {
    const bool started = StartBackgroundTask("Checking the backup...", [this, db = m_dbManager, selected = *m_confirmRestore](std::stop_token) -> std::function<void()> {
        const auto dbPath = db->GetDatabasePath();
        const auto entries = database::AutoBackup::List(dbPath);
        const auto entry = std::ranges::find(entries, selected.name, &database::AutoBackup::Entry::name);
        if (entry == entries.end() || entry->bytes != selected.bytes || entry->createdAtUnix != selected.createdAtUnix ||
            entry->replaced != selected.replaced) {
            return [this] {
                m_loadBackups = true;
                ShowToast("The backup changed or is missing. Select a backup again.", Toast::Error);
            };
        }
        if (!database::AutoBackup::RequestRestore(dbPath, selected.name)) {
            return [this] {
                m_loadBackups = true;
                ShowToast("Couldn't start the restore. Check that the OmniStats data folder is writable.", Toast::Error);
            };
        }
        return [this] {
            wchar_t path[MAX_PATH]{};
            GetModuleFileNameW(nullptr, path, MAX_PATH);
            const std::wstring args = L"--wait-for-exit " + std::to_wstring(GetCurrentProcessId());
            if (!m_hwnd || reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", path, args.c_str(), nullptr, SW_SHOWNORMAL)) <= 32) {
                ShowToast("Restart OmniStats to finish restoring the backup.", Toast::Info);
                return;
            }
            PostMessageW(m_hwnd, WM_CLOSE, 0, 0);
        };
    });
    if (started) {
        m_confirmRestore.reset();
        m_dataReviewOpener = {};
        RebuildSettings();
    }
}

void RmlUiController::DeleteHistoryMatch() {
    const auto detail = m_history.model.Detail();
    m_history.model.SetDeleteConfirm(false);
    if (!detail || !m_dbManager) return;
    StartBackgroundTask("Deleting match...", [this, db = m_dbManager, id = detail->matchId, account = m_history.model.Account()](std::stop_token) -> std::function<void()> {
        std::string error;
        const bool ok = db->DeleteMatch(id, account, error);
        return [this, ok, id, error = std::move(error)] {
            if (!ok) {
                ShowToast("Couldn't delete the match: " + error, Toast::Error);
                return;
            }
            if (m_history.model.Detail() && m_history.model.Detail()->matchId == id) m_history.model.CloseDetail(m_history.Document());
            ObserveHistoryPage(true);
            RefreshInsights(true);
            m_renderDirty = true;
            ShowToast("Match deleted.");
        };
    });
}

void RmlUiController::SaveMatchResult() {
    const auto detail = m_history.model.Detail();
    const std::string choice = m_history.model.ChosenResult();
    m_history.model.ChooseResult({});
    m_renderDirty = true;
    if (!detail || !detail->pending || choice.empty() || !m_dbManager) return;
    const bool won = choice == "win";
    StartBackgroundTask("Saving result...", [this, db = m_dbManager, mailbox = m_state->mailbox, id = detail->matchId, guid = detail->matchGuid, account = m_history.model.Account(), won](std::stop_token) -> std::function<void()> {
        std::string error;
        const bool ok = db->SetMatchResult(id, account, won, error, [mailbox, guid, won] {
            if (mailbox && !guid.empty()) mailbox->Post(MatchResultChosen{guid, won});
        });
        return [this, ok, id, won, error = std::move(error)] {
            if (!ok) {
                ShowToast("Couldn't save the result: " + error, Toast::Error);
                return;
            }
            if (m_history.model.Detail() && m_history.model.Detail()->matchId == id) m_history.model.CloseDetail(m_history.Document());
            ObserveHistoryPage(true);
            RefreshInsights(true);
            m_renderDirty = true;
            ShowToast(won ? "Saved as a win." : "Saved as a loss.");
        };
    });
}

void RmlUiController::ReviewHistoryDeletion() {
    const bool started = StartBackgroundTask({}, [this, db = m_dbManager](std::stop_token) -> std::function<void()> {
        std::string error;
        auto review = db ? db->ReviewLocalMatchHistory(error) : nullptr;
        if (!db) error = "Database is unavailable.";
        return [this, review = std::move(review), error = std::move(error)]() mutable {
            if (!m_confirmDeleteHistory) return;
            m_historyReview = std::move(review);
            m_historyReviewError = std::move(error);
            RebuildSettings();
        };
    });
    if (started) {
        m_confirmDeleteHistory = true;
        m_historyReview.reset();
        m_historyReviewError.clear();
        RebuildSettings();
    }
}

void RmlUiController::CancelDataReview() {
    m_confirmDeleteHistory = false;
    m_confirmRestore.reset();
    m_historyReview.reset();
    m_historyReviewError.clear();
    RebuildSettings();
    if (m_dataReviewOpener) {
        if (!m_dataReviewOpener->HasAttribute("disabled"))
            m_dataReviewOpener->Focus();
        else if (auto* search = Root("settings-root")->QuerySelector(".settings-search"))
            search->Focus();
    }
    m_dataReviewOpener = {};
}

void RmlUiController::DeleteLocalHistory() {
    const bool started = StartBackgroundTask("Deleting match history...", [this, mailbox = m_state->mailbox, review = m_historyReview](std::stop_token) -> std::function<void()> {
        std::string error = mailbox->DeleteLocalHistory(review);
        return [this, error = std::move(error)] {
            if (error.empty()) WatchUnsavedMatches();
            m_historyDeleteInProgress = false;
            m_loadBackups = true;
            if (!error.empty()) {
                ObserveHistoryPage(true);
                if (m_state->ui.showMenu && m_settingsPage == SettingsPage::DataSupport) {
                    m_confirmDeleteHistory = true;
                    m_historyReviewError = "Deletion stopped. Your history is still in the database. " + error;
                    RebuildSettings();
                } else {
                    ShowToast("Deletion stopped. " + error, Toast::Error);
                }
                return;
            }
            m_dataReviewOpener = {};
            m_state->ui.graphAccount.clear();
            m_config = Config::Read();
            m_insights.model.ClearArchivedSelection();
            m_insightsShowsEndedSession = false;
            m_sessionRecapDismissAtMs.reset();
            m_recapCapturePending = false;
            SnapshotState();
            m_lastRecapSequence = m_snap.live->recapSequence;
            RefreshInsights(true);
            RebuildSettings();
            RebuildVisibleUi(true);
            ShowToast("Deleted local history and saved player identity.");
        };
    });
    if (started) {
        m_confirmDeleteHistory = false;
        m_historyReview.reset();
        m_historyDeleteInProgress = true;
        m_history.model.CloseDetail();
        m_historyDetailKey = {};
        m_history.model.SetPageLoading(true);
        m_renderDirty = true;
    }
    RebuildSettings();
}

void RmlUiController::RecheckInterruptedSetup() {
    if (!m_state || m_backgroundTaskService.HasPendingTask()) return;
    {
        std::lock_guard lock(m_state->status->statsApiMutex);
        auto& repair = m_state->status->statsApiResult.repair;
        if (repair != StatsApiConfig::RepairState::InProgress) return;
        repair = StatsApiConfig::RepairState::Idle;
    }
    if (m_statsApiPrompt == StatsApiPrompt::Repairing) SetStatsApiPrompt(StatsApiPrompt::Hidden);
    CheckStatsApi(StatsApiAction::Check, false);
}

bool RmlUiController::CheckStatsApi(StatsApiAction action, bool showToast) {
    if (!m_state) return false;
    std::string path;
    {
        std::lock_guard lock(m_state->status->statsApiMutex);
        auto& result = m_state->status->statsApiResult;
        if (result.repair == StatsApiConfig::RepairState::InProgress) return false;
        if (action != StatsApiAction::Check) path = result.path.empty() ? m_config.rocket_league_stats_api_config_path : result.path;
        if (action == StatsApiAction::Check || path.empty()) {
            m_state->status->statsApiChecked.store(false);
            result = {};
        }
    }
    const auto generation = ++m_statsApiGeneration;
    m_pendingStatsApiCheck.reset();
    if (action == StatsApiAction::Check || path.empty()) {
        const auto started = m_statsApiCheck.StartTask({}, [this, generation, saved = m_config.rocket_league_stats_api_config_path, port = m_config.port, showToast](std::stop_token) -> std::function<void()> {
            auto result = StatsApiConfig::CheckConfig(saved, port);
            return [this, generation, saved, port, showToast, result = std::move(result)] {
                if (generation != m_statsApiGeneration || saved != m_config.rocket_league_stats_api_config_path || port != m_config.port) return;
                {
                    std::lock_guard lock(m_state->status->statsApiMutex);
                    m_state->status->statsApiResult = result;
                }
                m_state->status->statsApiChecked.store(true);
                if (m_telemetry) m_telemetry->RecordStatsApiCheck(result.status);
                if (showToast) {
                    const auto connection = m_state->status->statsApiConnection.load(std::memory_order_relaxed);
                    ShowToast(DescribeStatsApi(result, true, connection).title, result.status == StatsApiConfig::Status::Valid ? Toast::Success : Toast::Error);
                }
            };
        },
                                                       {});
        if (!started) m_pendingStatsApiCheck = showToast;
        return true;
    }
    bool remember = false;
    if (action == StatsApiAction::Setup) {
        auto* form = m_onboarding.IsVisible() ? m_onboarding.Document() : Root("prompt-root");
        auto* optIn = form ? form->QuerySelector("[data-setting='remember_stats_api_repair']") : nullptr;
        remember = optIn && optIn->IsVisible(true) && optIn->HasAttribute("checked");
    }
    // The elevated updater can wait on a UAC prompt indefinitely, so it never runs on the render thread.
    const bool started = StartBackgroundTask({}, [this, path, saved = m_config.rocket_league_stats_api_config_path, port = m_config.port, showToast, action, remember](std::stop_token stop) -> std::function<void()> {
        using Status = StatsApiConfig::Status;
        auto result = StatsApiConfig::VerifyConfig(path, port);
        bool repaired = false;
        if (result.CanRepair() && StatsApiIni::IsStatsApiFileName(result.path) && !stop.stop_requested()) {
            repaired = ExternalUpdaterLauncher::RepairStatsApiConfig(result.path, port, stop);
        }
        result = StatsApiConfig::CheckConfig(saved, port);
        if (result.status != Status::Valid) result.repair = StatsApiConfig::RepairState::Failed;
        return [this, result = std::move(result), showToast, action, remember, repaired] {
            const bool valid = result.status == StatsApiConfig::Status::Valid;
            if (valid && repaired && remember) {
                Config::Update([](ConfigData& c) { c.stats_api_startup_behavior = "auto_fix"; });
                m_config = Config::Read();
            }
            {
                std::lock_guard lock(m_state->status->statsApiMutex);
                m_state->status->statsApiResult = result;
            }
            m_state->status->statsApiChecked.store(true);
            if (m_telemetry) {
                if (result.status != StatsApiConfig::Status::Valid) {
                    m_telemetry->RecordSetupFriction(TelemetryManager::Milestone::SetupStatsApiRepairFailed);
                } else if (result.rlRunning) {
                    // Rocket League reads the Stats API config only at startup.
                    m_telemetry->RecordSetupFriction(TelemetryManager::Milestone::SetupStatsApiRestartNeeded);
                }
            }
            if (action == StatsApiAction::Automatic) {
                if (!valid)
                    ShowToast("Couldn't fix the Stats API. Check Settings > Troubleshooting.", Toast::Error);
                else if (repaired)
                    ShowToast(result.rlRunning ? "Stats API fixed. Restart Rocket League to apply it." : "Stats API fixed.");
            } else if (showToast) {
                ShowToast(valid ? (result.rlRunning ? "Stats API ready. Restart Rocket League to apply changes." : "Stats API ready.")
                                : "Couldn't fix the Stats API. Check Troubleshooting.",
                          valid ? Toast::Success : Toast::Error);
            }
            if (m_state->ui.showMenu) RebuildSettings();
            if (m_onboarding.IsVisible()) RefreshOnboarding();
            if (m_statsApiPrompt == StatsApiPrompt::Repairing) {
                SetStatsApiPrompt(valid ? StatsApiPrompt::Repaired : result.CanRepair() ? StatsApiPrompt::Failed
                                                                                        : StatsApiPrompt::NotFound);
            }
        };
    });
    if (started) {
        std::lock_guard lock(m_state->status->statsApiMutex);
        m_state->status->statsApiResult.repair = StatsApiConfig::RepairState::InProgress;
    }
    return started;
}

void RmlUiController::BrowseStatsApiPath() {
    const std::string selected = PromptForFile(m_hwnd, L"Choose TAStatsAPI.ini or DefaultStatsAPI.ini in TAGame\\Config",
                                               L"Stats API config (*StatsAPI.ini)", L"*StatsAPI.ini");
    if (selected.empty()) return;
    std::string normalized;
    if (!ValidateStatsApiPath(selected, normalized, m_statsApiPathError)) {
        ShowToast(m_statsApiPathError, Toast::Error);
        return;
    }
    m_statsApiPathError.clear();
    Config::Update([&](ConfigData& c) { c.rocket_league_stats_api_config_path = normalized; });
    m_config = Config::Read();
    CheckStatsApi(StatsApiAction::Check);
}

bool RmlUiController::StartBackgroundTask(std::string startedToast, std::function<std::function<void()>(std::stop_token)> work) {
    const bool started = m_backgroundTaskService.StartTask(
        std::move(startedToast),
        std::move(work),
        [this](std::string msg, bool err) { ShowToast(std::move(msg), err ? Toast::Error : Toast::Info); });
    m_renderDirty = true;
    return started;
}

void RmlUiController::PublishBackgroundTaskCompletion() {
    m_backgroundTaskService.PublishCompletion();
    m_backupListTask.PublishCompletion();
    if (!m_state || !m_state->ui.showMenu || m_settingsPage != SettingsPage::DataSupport) {
        m_loadBackups = true;
        m_backups.reset();
    } else if (m_loadBackups) {
        m_backups.reset();
        if (!m_dbManager || DatabaseDetail::IsInMemoryDbPath(m_dbManager->GetDatabasePath())) {
            m_backups.emplace();
            m_loadBackups = false;
        } else if (m_backupListTask.StartTask({}, [this, db = m_dbManager](std::stop_token) -> std::function<void()> {
                       auto backups = database::AutoBackup::List(db->GetDatabasePath());
                       return [this, backups = std::move(backups)]() mutable {
                           if (!m_loadBackups) m_backups = std::move(backups);
                       };
                   },
                                              {})) {
            m_loadBackups = false;
        }
    }
    m_statsApiCheck.PublishCompletion();
    if (m_pendingStatsApiCheck && !m_statsApiCheck.IsRunning()) CheckStatsApi(StatsApiAction::Check, *m_pendingStatsApiCheck);
}
