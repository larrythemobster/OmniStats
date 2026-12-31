#include "RmlUiControllerStateFixture.hpp"
#include "core/pro/EntitlementService.hpp"
#include <RmlUi/Core/Animation.h>
#include "../LiveMatchStoreTestAccess.hpp"

TEST_F(RmlUiControllerStateTest, OverlayRenderSelfRepairsPersistedUndersizedContainer) {
    Config::Update([](ConfigData& c) {
        for (auto& container : c.overlay_layout.containers) {
            if (container.id == "main_stack") {
                container.w = 50.0f;
                container.h = 50.0f;
                break;
            }
        }
    },
                   true);

    auto state = std::make_shared<UiState>();
    state->SetOverlayVisible(true);
    RmlUiController controller(state, nullptr);
    const ConfigData config = Config::Read();
    controller.Update(config);

    const auto it = std::find_if(config.overlay_layout.containers.begin(), config.overlay_layout.containers.end(), [](const auto& container) {
        return container.id == "main_stack";
    });
    ASSERT_NE(it, config.overlay_layout.containers.end());
    EXPECT_FALSE(RenderOverlayContainer(controller, *it).empty());

    const ConfigData repaired = Config::Read();
    const auto repairedIt = std::find_if(repaired.overlay_layout.containers.begin(), repaired.overlay_layout.containers.end(), [](const auto& container) {
        return container.id == "main_stack";
    });
    ASSERT_NE(repairedIt, repaired.overlay_layout.containers.end());
    EXPECT_GE(repairedIt->w, 410.0f);
    EXPECT_GE(repairedIt->h, 120.0f);
}

TEST_F(RmlUiControllerStateTest, DashboardAndOverlaySessionCardsKeepCompactLegacySemantics) {
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.sessionTotals.wins = 2;
        ms.sessionTotals.losses = 1;
        ms.sessionTotals.shots = 4;
        ms.sessionTotals.shotsTotal = 9;
    });

    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());

    const std::string dashboard = RenderSessionWidget(controller, true);
    const std::string overlay = RenderSessionWidget(controller, false);
    const std::string sessionView = RenderSessionView(controller);
    const std::string unusedFullBranch = RenderFullSession(controller);
    EXPECT_EQ(dashboard.find("Shots"), std::string::npos);
    EXPECT_EQ(overlay.find("Shots"), std::string::npos);
    EXPECT_EQ(sessionView.find("Shots"), std::string::npos);
    EXPECT_NE(unusedFullBranch.find("<div class='label'>Shots</div>"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, DashboardWidgetsSpanFullWidthWithoutCollapsing) {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL featureLevel;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                 &device, &featureLevel, &context))) {
        GTEST_SKIP() << "WARP not available.";
    }
    auto state = std::make_shared<UiState>();
    Config::Update([](ConfigData& c) {
        c.second_monitor_mode = true;
    },
                   true);
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, device.Get(), context.Get(), 1223, 1032, 1.0f));
    controller.Update(Config::Read());
    ASSERT_NE(Document(controller), nullptr);
    controller.Render();

    Rml::ElementList widgets;
    Document(controller)->QuerySelectorAll(widgets, ".dashboard-widget");
    EXPECT_GT(widgets.size(), 0u);
    for (auto* widget : widgets) {
        EXPECT_GT(widget->GetOffsetWidth(), 200.0f);
    }
}

TEST_F(RmlUiControllerStateTest, DashboardGamemodeBreakdownKeepsLegacyScopeSelector) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";

    auto state = std::make_shared<UiState>();
    state->SetOverlayVisible(true);
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    const char* seed = R"(
        INSERT INTO Matches (id, timestamp, win, gamemode) VALUES
            (1, '2026-01-01', 1, '2v2'), (2, '2026-01-02', 0, '2v2');
        INSERT INTO MatchPlayers (match_id, primary_id) VALUES (1, 'Steam|breakdown'), (2, 'Steam|breakdown');
    )";
    ASSERT_EQ(sqlite3_exec(db->GetRawDb(), seed, nullptr, nullptr, nullptr), SQLITE_OK);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.sessionGamemodes["2v2"] = GamemodeStat{.wins = 3, .losses = 0, .total = 3};
    });
    ConfigData config = Config::Read();
    config.gamemode_breakdown_scope = "all_time";
    config.last_primary_id = "Steam|breakdown";
    config.show_gamemode_record_1v1 = false;
    config.show_gamemode_record_2v2 = true;
    config.show_gamemode_record_3v3 = false;
    config.second_monitor_mode = true;
    config.overlay_layout = OverlayLayout::DefaultOverlayLayout();
    config.dashboard_layout = DashboardLayout::DefaultLayout();
    WidgetSettings::SetEnabled(config, DashboardLayout::WidgetId::GamemodeBreakdown, true, true, 1200.0f, 900.0f);
    WidgetSettings::SetEnabled(config, DashboardLayout::WidgetId::GamemodeBreakdown, false, true, 1200.0f, 900.0f);

    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(config);
    ASSERT_TRUE(WaitForTestCondition([&] { return db->AccountStatsModel().Read().state == database::ReadState::Ready; }));
    controller.Update(config, false);
    RmlContext(controller)->Update();

    constexpr auto scopeSelector = "select[data-setting='gamemode_breakdown_scope']";
    constexpr auto breakdownSelector = "[data-live-widget='gamemodes']";
    const auto record = [](Rml::Element* widget) {
        auto* score = widget->QuerySelector(".gamemode-breakdown .mono");
        return score ? score->GetInnerRML() : Rml::String{};
    };
    auto* dashboard = DashboardRoot(controller)->QuerySelector(breakdownSelector);
    ASSERT_NE(dashboard, nullptr);
    auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(dashboard->GetParentNode()->QuerySelector(scopeSelector));
    ASSERT_NE(select, nullptr);
    EXPECT_EQ(select->GetValue(), "all_time");
    EXPECT_EQ(record(dashboard), "1-1");

    config.second_monitor_mode = false;
    controller.Update(config);
    RmlContext(controller)->Update();
    auto* overlay = OverlayRoot(controller)->QuerySelector(breakdownSelector);
    ASSERT_NE(overlay, nullptr);
    EXPECT_EQ(overlay->QuerySelector(scopeSelector), nullptr);
    EXPECT_EQ(record(overlay), "1-1");

    auto* container = overlay->Closest("[data-container]");
    ASSERT_NE(container, nullptr);
    SimulateOverlayDragStart(controller, container->GetAttribute<Rml::String>("data-container", ""), 40.0f, 40.0f);
    config.gamemode_breakdown_scope = "current_session";
    controller.Update(config);
    RmlContext(controller)->Update();
    EXPECT_EQ(OverlayRoot(controller)->QuerySelector(breakdownSelector), overlay);
    EXPECT_EQ(record(overlay), "1-1");
    ClearOverlayDrag(controller);
    controller.Update(config, false);
    RmlContext(controller)->Update();
    EXPECT_EQ(OverlayRoot(controller)->QuerySelector(breakdownSelector), overlay);
    EXPECT_EQ(record(overlay), "3-0");

    config.second_monitor_mode = true;
    controller.Update(config);
    RmlContext(controller)->Update();
    dashboard = DashboardRoot(controller)->QuerySelector(breakdownSelector);
    ASSERT_NE(dashboard, nullptr);
    EXPECT_EQ(record(dashboard), "3-0");
}

TEST_F(RmlUiControllerStateTest, ActiveOverlayDragPreservesCoordinatesAndPreventsRebuilds) {
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ConfigData config = Config::Read();
    ASSERT_FALSE(config.overlay_layout.containers.empty());
    controller.Update(config);

    const std::string containerId = config.overlay_layout.containers.front().id;
    SimulateOverlayDragStart(controller, containerId, 550.0f, 350.0f);

    EXPECT_TRUE(controller.WantsInteraction());

    // Polling replaces persisted config without overwriting the gesture draft.
    config.overlay_layout.containers.front().x = 25.0f;
    config.overlay_layout.containers.front().y = 35.0f;
    controller.Update(config);

    const auto [curX, curY] = GetContainerPos(controller, containerId);
    EXPECT_EQ(curX, 25.0f);
    EXPECT_EQ(curY, 35.0f);
    const auto [dragX, dragY] = GetDragPos(controller);
    EXPECT_EQ(dragX, 550.0f);
    EXPECT_EQ(dragY, 350.0f);
}

TEST_F(RmlUiControllerStateTest, OverlayContainerResizeHandleVisibleInEditMode) {
    auto state = std::make_shared<UiState>();
    state->SetOverlayVisible(true);
    state->ui.dashboardLayoutEditMode = true;
    RmlUiController controller(state, nullptr);

    OverlayLayout::ContainerConfig container;
    container.id = "lobby_ranks";
    container.widgets = {DashboardLayout::WidgetId::LobbyRanks};

    ConfigData config = Config::Read();
    config.show_lobby_ranks_overlay = true;
    controller.Update(config);

    const std::string html = RenderOverlayContainer(controller, container, true);
    EXPECT_NE(html.find("data-action='overlay-resize'"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, MovingOverlayBetweenMonitorsReclampsWithoutOverwritingPlacement) {
    WarpDevice warp;
    if (!warp.Create(1920, 1080)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) {
        c.ui_scale = 1.0f;
        OverlayLayout::ContainerConfig card;
        c.overlay_layout.disabledWidgets.clear();
        card.id = "edge";
        card.x = 1300;
        card.y = 900;
        card.w = 600;
        card.h = 160;
        card.widgets = {DashboardLayout::WidgetId::SessionStats};
        c.overlay_layout.containers = {card};
    },
                   false);
    auto state = std::make_shared<UiState>();
    state->ui.dashboardLayoutEditMode = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1920, 1080, 1.0f));
    controller.Render();
    for (const float dpi : {1.0f, 1.5f}) {
        controller.Resize(1280, 720, dpi);
        controller.Render();
        auto* resizedCard = OverlayRoot(controller)->QuerySelector("[data-container='edge']");
        ASSERT_NE(resizedCard, nullptr);
        EXPECT_LE(resizedCard->GetAbsoluteLeft() + resizedCard->GetOffsetWidth(), 1280.0f);
        EXPECT_LT(resizedCard->GetAbsoluteTop(), 720.0f);
        controller.Resize(1920, 1080, 1.0f);
        controller.Render();
        auto* large = OverlayRoot(controller)->QuerySelector("[data-container='edge']");
        ASSERT_NE(large, nullptr);
        EXPECT_NEAR(large->GetAbsoluteLeft(), 1300.0f, 1.0f);
        EXPECT_NEAR(large->GetAbsoluteTop(), 900.0f, 1.0f);
        EXPECT_FLOAT_EQ(Config::Read().overlay_layout.containers.front().h, 160.0f);
    }
}

// A position saved at one text size must not park a card off screen at another.
TEST_F(RmlUiControllerStateTest, OverlayCardStaysOnScreenAfterScaleIncrease) {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL featureLevel;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                 &device, &featureLevel, &context))) {
        GTEST_SKIP() << "WARP device creation not available in this environment.";
    }
    HWND hwnd = CreateWindowExA(0, "STATIC", "test", WS_POPUP, 0, 0, 1920, 1080, nullptr, nullptr,
                                GetModuleHandle(nullptr), nullptr);
    ASSERT_NE(hwnd, nullptr);

    Config::Update([](ConfigData& c) {
        c.overlay_layout.containers.clear();
        c.overlay_layout.disabledWidgets.clear();
        OverlayLayout::ContainerConfig container;
        container.id = "edge";
        container.x = 1300.0f;
        container.y = 900.0f;
        container.w = 600.0f;
        container.h = 160.0f;
        container.widgets = {DashboardLayout::WidgetId::SessionStats};
        c.overlay_layout.containers.push_back(container);
    },
                   true);

    auto state = std::make_shared<UiState>();
    state->SetOverlayVisible(true);
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(hwnd, device.Get(), context.Get(), 1920, 1080, 1.0f));

    ConfigData config = Config::Read();
    config.ui_scale = 1.5f;
    controller.Update(config);
    controller.Render();

    auto* card = OverlayRoot(controller)->QuerySelector("[data-container='edge']");
    ASSERT_NE(card, nullptr);
    const Rml::Vector2f offset = card->GetAbsoluteOffset(Rml::BoxArea::Border);
    EXPECT_NEAR(offset.x + card->GetOffsetWidth(), 1920.0f, 0.5f);
    EXPECT_LT(offset.y, 1080.0f);

    DestroyWindow(hwnd);
}

// Live telemetry must not replace the overlay DOM between mousedown and
// mouseup: RmlUi only emits `click` when both land on the same element, so a
// rebuild in between silently swallowed every overlay control click.
TEST_F(RmlUiControllerStateTest, OverlayControlsStayClickableWhileTelemetryUpdates) {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL featureLevel;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                 &device, &featureLevel, &context))) {
        GTEST_SKIP() << "WARP device creation not available in this environment.";
    }
    HWND hwnd = CreateWindowExA(0, "STATIC", "test", WS_POPUP, 0, 0, 1920, 1080, nullptr, nullptr,
                                GetModuleHandle(nullptr), nullptr);
    ASSERT_NE(hwnd, nullptr);

    Config::Update([](ConfigData& c) { c.overlay_layout.toolboxOpen = false; }, true);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    state->ui.dashboardLayoutEditMode = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(hwnd, device.Get(), context.Get(), 1920, 1080, 1.0f));
    controller.Update(Config::Read());
    controller.Render();

    auto* toggle = OverlayRoot(controller)->QuerySelector("[data-action='overlay-toggle-toolbox']");
    ASSERT_NE(toggle, nullptr);
    const Rml::Vector2f center = toggle->GetAbsoluteOffset() +
                                 Rml::Vector2f(toggle->GetOffsetWidth() * 0.5f, toggle->GetOffsetHeight() * 0.5f);
    const LPARAM position = MAKELPARAM(static_cast<int>(center.x), static_cast<int>(center.y));

    controller.ProcessWindowMessage(hwnd, WM_MOUSEMOVE, 0, position);
    controller.Render();
    controller.ProcessWindowMessage(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, position);

    // A telemetry tick between press and release must not invalidate the target.
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.currentMatch.goals += 1;
    });
    controller.Update(Config::Read());
    controller.Render();
    EXPECT_EQ(OverlayRoot(controller)->QuerySelector("[data-action='overlay-toggle-toolbox']"), toggle);

    controller.ProcessWindowMessage(hwnd, WM_LBUTTONUP, 0, position);
    controller.Render();
    EXPECT_TRUE(Config::Read().overlay_layout.toolboxOpen) << "overlay toolbox click was swallowed";
    EXPECT_TRUE(controller.HasPendingInteractionUpdate()) << "click should bypass the data update timer";
    controller.Update(Config::Read(), false);
    EXPECT_FALSE(controller.HasPendingInteractionUpdate());

    DestroyWindow(hwnd);
}

// Switching window modes changes the client size. Settings must be re-centered
// for the new size instead of staying positioned for the old one, which clipped
// every control off the right edge of the dashboard window.
// Outside edit mode a container auto-fits its visible widgets. Dragging must be
// clamped to that rendered height, not the taller saved/default geometry, or
// short cards cannot be moved into the lower part of the screen.
TEST_F(RmlUiControllerStateTest, ShortOverlayCardCanBeDraggedToTheBottomOfTheScreen) {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL featureLevel;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                 &device, &featureLevel, &context))) {
        GTEST_SKIP() << "WARP device creation not available in this environment.";
    }
    HWND hwnd = CreateWindowExA(0, "STATIC", "test", WS_POPUP, 0, 0, 1920, 1080, nullptr, nullptr,
                                GetModuleHandle(nullptr), nullptr);
    ASSERT_NE(hwnd, nullptr);

    Config::Update([](ConfigData& c) {
        c.show_lobby_ranks_overlay = true;
        c.overlay_layout.containers.clear();
        OverlayLayout::ContainerConfig lobby;
        lobby.id = "lobby_ranks";
        lobby.x = 20.0f;
        lobby.y = 60.0f;
        lobby.w = 0.0f;
        lobby.h = 0.0f;
        lobby.widgets = {DashboardLayout::WidgetId::LobbyRanks};
        c.overlay_layout.containers.push_back(lobby);
    },
                   true);

    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        PlayerData player;
        player.primaryId = "Epic|drag";
        player.name = "Dragged Player";
        player.fetched = true;
        ms.roster[player.primaryId] = player;
    });

    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(hwnd, device.Get(), context.Get(), 1920, 1080, 1.0f));
    controller.Update(Config::Read());
    controller.Render();

    auto* card = OverlayRoot(controller)->QuerySelector("[data-container='lobby_ranks']");
    ASSERT_NE(card, nullptr);
    const float renderedHeight = card->GetOffsetHeight();
    ASSERT_GT(renderedHeight, 1.0f);
    // The saved geometry resolves much taller than the auto-fitted card.
    ASSERT_LT(renderedHeight, 300.0f);

    // Press near the card's top-left so the press cannot land on the Settings window.
    const Rml::Vector2f grip = card->GetAbsoluteOffset() + Rml::Vector2f(20.0f, 10.0f);
    controller.ProcessWindowMessage(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(static_cast<int>(grip.x), static_cast<int>(grip.y)));
    controller.Render();
    controller.ProcessWindowMessage(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(static_cast<int>(grip.x), static_cast<int>(grip.y)));
    controller.ProcessWindowMessage(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(static_cast<int>(grip.x), 1000));
    EXPECT_EQ(GetContainerPos(controller, "lobby_ranks").second, 60.0f);
    EXPECT_GT(GetDragPos(controller).second, 850.0f);
    controller.Update(Config::Read(), true);
    EXPECT_GT(GetDragPos(controller).second, 850.0f);
    controller.ProcessWindowMessage(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(static_cast<int>(grip.x), 1000));
    controller.Render();

    const auto [movedX, movedY] = GetContainerPos(controller, "lobby_ranks");
    // Without the fix the drag stops at 1080 - 360 (the resolved default height).
    EXPECT_GT(movedY, 850.0f) << "drag was clamped against phantom container height";
    EXPECT_LE(movedY + renderedHeight, 1080.0f);
    EXPECT_GE(movedX, 0.0f);

    DestroyWindow(hwnd);
}

TEST_F(RmlUiControllerStateTest, DockedOverlayWidgetCanBeDraggedOutInEditMode) {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL featureLevel;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                 &device, &featureLevel, &context))) {
        GTEST_SKIP() << "WARP device creation not available in this environment.";
    }
    HWND hwnd = CreateWindowExA(0, "STATIC", "test", WS_POPUP, 0, 0, 1920, 1080, nullptr, nullptr,
                                GetModuleHandle(nullptr), nullptr);
    ASSERT_NE(hwnd, nullptr);

    Config::Update([](ConfigData& c) {
        c.overlay_layout.containers.clear();
        OverlayLayout::ContainerConfig stack;
        stack.id = "stack";
        stack.x = 40.0f;
        stack.y = 60.0f;
        stack.visibility.mode = OverlayLayout::Visibility::AfterEvent;
        stack.visibility.seconds = 27;
        c.overlay_layout.widgetVisibility.clear();
        c.overlay_layout.disabledWidgets.clear();
        stack.widgets = {DashboardLayout::WidgetId::LiveRoster, DashboardLayout::WidgetId::SessionStats};
        c.overlay_layout.containers.push_back(stack);
    },
                   true);

    auto state = std::make_shared<UiState>();
    state->ui.dashboardLayoutEditMode = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(hwnd, device.Get(), context.Get(), 1920, 1080, 1.0f));
    controller.Update(Config::Read());
    controller.Render();

    const auto press = [&](Rml::Element* handle, int toX, int toY) {
        const Rml::Vector2f grip = handle->GetAbsoluteOffset() + Rml::Vector2f(10.0f, 5.0f);
        const LPARAM at = MAKELPARAM(static_cast<int>(grip.x), static_cast<int>(grip.y));
        controller.ProcessWindowMessage(hwnd, WM_MOUSEMOVE, 0, at);
        controller.Render();
        controller.ProcessWindowMessage(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, at);
        controller.ProcessWindowMessage(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(toX, toY));
        controller.ProcessWindowMessage(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(toX, toY));
        controller.Render();
    };
    const auto handleFor = [&] {
        return OverlayRoot(controller)->QuerySelector("[data-action='overlay-widget-drag'][data-widget='session']");
    };

    auto* handle = handleFor();
    ASSERT_NE(handle, nullptr);
    const Rml::Vector2f grip = handle->GetAbsoluteOffset() + Rml::Vector2f(10.0f, 5.0f);
    press(handle, static_cast<int>(grip.x), static_cast<int>(grip.y));
    ASSERT_EQ(Config::Read().overlay_layout.containers.size(), 1u) << "a click on the handle must not undock";

    press(handleFor(), 1400, 700);
    const auto config = Config::Read();
    const auto& containers = config.overlay_layout.containers;
    ASSERT_EQ(containers.size(), 2u);
    const auto timing = OverlayLayout::GetWidgetVisibility(config.overlay_layout, DashboardLayout::WidgetId::SessionStats);
    EXPECT_EQ(timing.mode, OverlayLayout::Visibility::AfterEvent);
    EXPECT_EQ(timing.seconds, 27);
    const auto source = std::find_if(containers.begin(), containers.end(), [](const auto& c) { return c.id == "stack"; });
    ASSERT_NE(source, containers.end());
    EXPECT_EQ(source->widgets, (std::vector<DashboardLayout::WidgetId>{DashboardLayout::WidgetId::LiveRoster}));
    const auto detached = std::find_if(containers.begin(), containers.end(), [](const auto& c) { return c.id != "stack"; });
    ASSERT_NE(detached, containers.end());
    EXPECT_EQ(detached->widgets, (std::vector<DashboardLayout::WidgetId>{DashboardLayout::WidgetId::SessionStats}));
    EXPECT_GT(detached->x, 1300.0f);

    DestroyWindow(hwnd);
}

TEST_F(RmlUiControllerStateTest, OverlayEditorHidesAndRestoresCardsWithoutLosingPosition) {
    WarpDevice warp;
    if (!warp.Create(1280, 720)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) {
        c.second_monitor_mode = false;
        c.overlay_layout = OverlayLayout::DefaultOverlayLayout();
        c.overlay_layout.toolboxOpen = true;
    },
                   false);
    auto state = std::make_shared<UiState>();
    state->ui.dashboardLayoutEditMode = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 720, 1.0f));
    const auto find = [&](const char* selector) {
        controller.Update(Config::Read());
        controller.Render();
        return OverlayRoot(controller)->QuerySelector(selector);
    };
    auto* roster = find(".overlay-card[data-container='main_stack']");
    ASSERT_NE(roster, nullptr);
    const float start = roster->GetAbsoluteLeft();
    EXPECT_LT(start + roster->GetOffsetWidth(), 1280);
    auto* hide = find(".overlay-toolbox [data-card='live-roster'][data-action='preview-hide']");
    ASSERT_NE(hide, nullptr);
    Click(controller, hide);
    EXPECT_EQ(find(".roster-header"), nullptr);
    auto* show = find(".overlay-toolbox [data-card='live-roster'][data-action='preview-restore']");
    ASSERT_NE(show, nullptr);
    Click(controller, show);
    ASSERT_NE(find(".roster-header"), nullptr);
    roster = find(".overlay-card[data-container='main_stack']");
    ASSERT_NE(roster, nullptr);
    EXPECT_NEAR(roster->GetAbsoluteLeft(), start, 1.0f);
}

TEST_F(RmlUiControllerStateTest, OverlayLiveStatsHonorExplicitTimingWithoutRosterOrShortcuts) {
    using Id = DashboardLayout::WidgetId;
    using Visibility = OverlayLayout::Visibility;
    WarpDevice warp;
    if (!warp.Create(1280, 720)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    auto config = Config::Read();
    config.ResetLayouts();
    config.motion_level = 0;
    config.key_expand = config.key_overlay = 0;
    config.gamepad_expand = config.gamepad_overlay = -1;
    config.gamepad_expand_raw_button = config.gamepad_overlay_raw_button = -1;
    WidgetSettings::SetEnabled(config, Id::LiveRoster, false, false, 1280, 720);
    auto& rule = config.overlay_layout.widgetVisibility[Id::LiveMatchStats];
    rule = {.mode = Visibility::Always, .hideDuringReplay = true};
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 720, 1.f));
    const auto shown = [&] {
        controller.Update(config);
        controller.Render();
        auto* stats = OverlayRoot(controller)->QuerySelector("[data-live-widget='live-match']");
        return stats && stats->IsVisible(true);
    };
    EXPECT_TRUE(shown());
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.inMatch = true;
        match.inGoalReplay = true;
    });
    EXPECT_FALSE(shown());
    rule.mode = Visibility::AlwaysInMatch;
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.inGoalReplay = false; });
    EXPECT_TRUE(shown());
    rule = {.mode = Visibility::AfterEvent, .event = Visibility::FirstCountdown, .seconds = 5};
    EXPECT_FALSE(shown());
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.firstCountdownOfMatchMs = RmlUiDetail::SteadyNowMs();
    });
    EXPECT_TRUE(shown());
    rule = {.mode = Visibility::KeyHeld};
    EXPECT_FALSE(shown());
    state->SetOverlayVisible(true);
    EXPECT_TRUE(shown());
}

TEST_F(RmlUiControllerStateTest, OverlayDefaultHoldAndDetailsFitMeasuredTeamsAcrossDpi) {
    WarpDevice warp;
    if (!warp.Create(1920, 1080)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    auto config = Config::Read();
    config.ResetLayouts();
    config.motion_level = 0;
    config.enable_mmr_tracking = true;
    config.key_expand = VK_F7;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1920, 1080, 1.f));
    controller.Update(config);
    struct Screen {
        int width, height;
        float dpi;
    };
    for (const Screen screen : {Screen{1280, 720, 1.f}, {1366, 768, 1.25f}, {1920, 1080, 1.5f}, {1024, 768, 1.f}}) {
        SCOPED_TRACE(screen.width);
        controller.Resize(screen.width, screen.height, screen.dpi);
        for (int count : {1, 3}) {
            SCOPED_TRACE(count);
            LiveMatchStoreTestAccess::Update(*state->liveMatch, [count](MatchState& match) {
                match.inMatch = true;
                match.playlistId = count == 1 ? 10 : 13;
                match.roster.clear();
                for (int i = 0; i < 2 * count; ++i) {
                    PlayerData player;
                    player.team = i % 2;
                    player.primaryId = "Epic|player" + std::to_string(i);
                    player.name = "LongNameWithNoSpaces" + std::to_string(i);
                    player.fetched = player.hasLifetimeData = true;
                    player.playlists = {{"1v1", 1000}, {"2v2", 1200}, {"3v3", 1150}};
                    player.lifetimeWinsWith = 11;
                    player.lifetimeLossesAgainst = 12;
                    match.roster[player.primaryId] = player;
                }
            });
            state->SetOverlayVisible(true);
            const auto shown = [&](const char* selector) {
                auto* widget = OverlayRoot(controller)->QuerySelector(selector);
                return widget && widget->IsVisible(true);
            };
            for (bool details : {false, true, false}) {
                SCOPED_TRACE(details);
                state->ui.h2hExpanded = details;
                controller.Update(config, false);
                controller.Render();
                EXPECT_EQ(shown("[data-live-widget='live-roster']"), !details);
                EXPECT_EQ(shown("[data-live-widget='lobby-ranks']"), details);
                EXPECT_EQ(shown("[data-live-widget='live-match']"), details);
                EXPECT_EQ(shown("[data-live-widget='previous-games']"), details);
                Rml::ElementList cards;
                OverlayRoot(controller)->QuerySelectorAll(cards, ".overlay-card");
                float leftBottom = 0.f, rightBottom = 0.f;
                for (auto* card : cards) {
                    if (!card->IsVisible(true)) continue;
                    const float x = card->GetAbsoluteLeft(), y = card->GetAbsoluteTop();
                    const float w = card->GetOffsetWidth(), h = card->GetOffsetHeight();
                    EXPECT_GT(w, 0);
                    EXPECT_GT(h, 0);
                    EXPECT_GT(x, 0);
                    EXPECT_LT(x + w, screen.width);
                    const bool right = x > screen.width / 2.f;
                    EXPECT_TRUE(right ? x >= screen.width * .68f : x + w <= screen.width * .32f);
                    auto& bottom = right ? rightBottom : leftBottom;
                    EXPECT_GT(y, bottom);
                    bottom = y + h;
                    EXPECT_LE(bottom, right ? screen.height * .70f : screen.height);
                }
                state->SetOverlayVisible(false);
                controller.Update(config, false);
                controller.Render();
                EXPECT_FALSE(shown("[data-live-widget='live-roster']"));
                EXPECT_FALSE(shown("[data-live-widget='live-match']"));
                EXPECT_FALSE(shown("[data-live-widget='lobby-ranks']"));
                EXPECT_TRUE(shown("[data-live-widget='demos']"));
                state->SetOverlayVisible(true);
            }
        }
    }
}

TEST_F(RmlUiControllerStateTest, MatchStatsShortcutWorksAfterMovingOrUndockingCards) {
    using Id = DashboardLayout::WidgetId;
    WarpDevice warp;
    if (!warp.Create(1920, 1080)) GTEST_SKIP() << "WARP not available.";
    for (const bool undocked : {false, true}) {
        SCOPED_TRACE(undocked);
        auto state = std::make_shared<UiState>();
        auto config = Config::Read();
        config.ResetLayouts();
        config.motion_level = 0;
        config.key_expand = VK_F7;
        auto& layout = config.overlay_layout;
        for (auto& card : layout.containers) {
            card.SetPosition(card.x, card.y);
            if (card.id != "main_stack") continue;
            card.alignRight = true;
            if (undocked) std::erase(card.widgets, Id::LiveMatchStats);
        }
        if (undocked) {
            layout.containers.push_back({.id = "stats", .x = 500.f, .y = 300.f, .widgets = {Id::LiveMatchStats}, .userPositioned = true});
            layout.widgetVisibility[Id::LiveMatchStats] = {};
        }
        RmlUiController controller(state, nullptr);
        ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1920, 1080, 1.f));
        state->SetOverlayVisible(true);
        controller.Update(config);
        const auto shown = [&](const char* selector) {
            auto* widget = OverlayRoot(controller)->QuerySelector(selector);
            return widget && widget->IsVisible(true);
        };
        for (const bool expanded : {false, true, false}) {
            SCOPED_TRACE(expanded);
            state->ui.h2hExpanded = expanded;
            controller.Update(config, false);
            controller.Render();
            EXPECT_EQ(shown("[data-live-widget='live-match']"), expanded);
            EXPECT_TRUE(shown("[data-live-widget='live-roster']"));
            EXPECT_TRUE(shown("[data-live-widget='lobby-ranks']"));
            Rml::ElementList footers;
            OverlayRoot(controller)->QuerySelectorAll(footers, ".roster-footer");
            std::erase_if(footers, [](auto* footer) { return !footer->IsVisible(true); });
            ASSERT_EQ(footers.size(), 1u);
            const auto hint = footers.front()->GetInnerRML();
            EXPECT_NE(hint.find("F7"), std::string::npos);
            EXPECT_NE(hint.find(expanded ? "Hide stats" : "Match stats"), std::string::npos);
        }
    }
}

TEST_F(RmlUiControllerStateTest, OverlayEditorWarnsAboutCarWithoutMovingSavedCard) {
    WarpDevice warp;
    if (!warp.Create(1280, 720)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    auto config = Config::Read();
    config.ResetLayouts();
    config.overlay_layout.containers.front().SetPosition(525, 400);
    state->ui.dashboardLayoutEditMode = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 720, 1.f));
    controller.Update(config);
    controller.Render();
    auto* warning = OverlayRoot(controller)->QuerySelector("#overlay-hud-warning");
    ASSERT_NE(warning, nullptr);
    EXPECT_NE(warning->GetInnerRML().find("Car"), std::string::npos);
    state->ui.dashboardLayoutEditMode = false;
    state->SetOverlayVisible(true);
    controller.Update(config, false);
    controller.Render();
    auto* moved = OverlayRoot(controller)->QuerySelector("[data-container='demo_tracker']");
    ASSERT_NE(moved, nullptr);
    EXPECT_NEAR(moved->GetAbsoluteLeft(), 525.f, 1.f);
    EXPECT_NEAR(moved->GetAbsoluteTop(), 400.f, 1.f);
}

TEST_F(RmlUiControllerStateTest, OverlayKeyHoldKeepsCardIdentityAndRemovesHiddenCardFromHitTesting) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";

    auto state = std::make_shared<UiState>();
    state->SetOverlayVisible(true);
    ConfigData config = Config::Read();
    config.overlay_layout.containers = {{.id = "key-card", .x = 50.0f, .y = 50.0f, .widgets = {DashboardLayout::WidgetId::LiveRoster}}};
    config.overlay_layout.disabledWidgets.clear();
    config.overlay_layout.widgetVisibility.clear();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    auto* context = RmlContext(controller);
    context->ActivateTheme("motion", true);
    controller.Update(config);
    controller.Render();
    EXPECT_FALSE(controller.ShouldRender());

    config.show_running_indicator = !config.show_running_indicator;
    controller.Update(config);
    auto* root = OverlayRoot(controller);
    ASSERT_NE(root, nullptr);
    constexpr auto cardSelector = "[data-container='key-card']";
    auto* card = root->QuerySelector(cardSelector);
    ASSERT_NE(card, nullptr);
    constexpr auto rosterSelector = "[data-live-widget='live-roster']";
    auto* roster = card->QuerySelector(rosterSelector);
    ASSERT_NE(roster, nullptr);
    card->SetProperty("pointer-events", "auto");
    controller.Render();
    ASSERT_TRUE(card->IsVisible());
    EXPECT_FALSE(card->GetComputedValues().has_local_transform());
    EXPECT_FALSE(controller.ShouldRender());
    const Rml::Vector2f point = card->GetAbsoluteOffset() + Rml::Vector2f(5.0f, 5.0f);
    const auto hitsCard = [&] {
        auto* hit = context->GetElementAtPoint(point);
        return hit && hit->Closest(cardSelector) == card;
    };
    ASSERT_TRUE(hitsCard());
    EXPECT_FALSE(controller.WantsInteraction());

    for (const bool motion : {true, false}) {
        SCOPED_TRACE(motion);
        context->ActivateTheme("motion", motion);
        for (const bool visible : {false, true, false}) {
            state->SetOverlayVisible(visible);
            controller.Update(config, false);
            controller.Render();
            if (!visible) ASSERT_TRUE(WaitForHidden(controller, config, card));
            ASSERT_EQ(OverlayRoot(controller), root);
            ASSERT_EQ(root->QuerySelector(cardSelector), card);
            EXPECT_EQ(card->QuerySelector(rosterSelector), roster);
            EXPECT_EQ(card->IsVisible(), visible);
            EXPECT_EQ(hitsCard(), visible);
            EXPECT_FALSE(controller.WantsInteraction());
            EXPECT_EQ(controller.ShouldRender(), visible && motion);
            if (visible) EXPECT_EQ(card->GetComputedValues().has_local_transform(), motion);
        }
    }
}

TEST_F(RmlUiControllerStateTest, IdleOverlayLayoutRequestsNoWakeDeadlineAndDoesNotRenderExtraFrames) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";

    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));

    ConfigData config = Config::Read();
    config.second_monitor_mode = false;
    config.show_lobby_ranks_overlay = true;
    for (auto& container : config.overlay_layout.containers)
        if (container.id == "lobby_ranks") container.visibility = {.mode = OverlayLayout::Visibility::AfterEvent};
    RmlContext(controller)->ActivateTheme("motion", true);
    controller.Update(config, true);
    controller.Render();

    // With no timed windows active, no wake deadline is scheduled and ShouldRender is false.
    EXPECT_EQ(controller.NextVisibilityWakeMs(), std::nullopt);
    EXPECT_FALSE(controller.ShouldRender());

    // The entrance must not move the deadline or keep rendering for the entire countdown.
    const int64_t nowMs = RmlUiDetail::SteadyNowMs();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [nowMs](MatchState& ms) {
        ms.inMatch = true;
        ms.lastMatchStartMs = nowMs - 500;
        ms.firstCountdownOfMatchMs = nowMs;
    });

    controller.Update(config, false);
    EXPECT_EQ(controller.NextVisibilityWakeMs(), std::optional<int64_t>(nowMs + 8000));
    auto* lobby = OverlayRoot(controller)->QuerySelector("[data-container='lobby_ranks']");
    ASSERT_NE(lobby, nullptr);
    controller.Render();
    EXPECT_TRUE(lobby->IsVisible());
    EXPECT_TRUE(lobby->GetComputedValues().has_local_transform());
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Render();
        return !controller.ShouldRender();
    }));
    EXPECT_FALSE(lobby->GetComputedValues().has_local_transform());
    EXPECT_EQ(controller.NextVisibilityWakeMs(), std::optional<int64_t>(nowMs + 8000));
    EXPECT_FALSE(controller.ShouldRender());

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) { ++ms.currentMatch.shots; });
    controller.Update(config, false);
    controller.Render();
    EXPECT_FALSE(lobby->GetComputedValues().has_local_transform());
    EXPECT_FALSE(controller.ShouldRender());

    // Once the 8s window expires, the wake deadline clears and lobby_ranks hides.
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [nowMs](MatchState& ms) {
        ms.lastMatchStartMs = nowMs - 10000;
        ms.firstCountdownOfMatchMs = nowMs - 8000;
    });
    controller.Update(config, false);
    EXPECT_EQ(controller.NextVisibilityWakeMs(), std::nullopt);
    ASSERT_EQ(OverlayRoot(controller)->QuerySelector("[data-container='lobby_ranks']"), lobby);
    EXPECT_TRUE(WaitForHidden(controller, config, lobby));
    EXPECT_FALSE(controller.ShouldRender());
}

TEST_F(RmlUiControllerStateTest, FloatingCardsSavedForLargerDisplayStayOnScreen) {
    WarpDevice warp;
    if (!warp.Create(1280, 720)) GTEST_SKIP() << "WARP not available.";

    auto state = std::make_shared<UiState>();
    const int64_t nowMs = RmlUiDetail::SteadyNowMs();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [nowMs](MatchState& ms) {
        ms.summarySequence = 1;
        ms.summaryMatchGeneration = ms.activeMatchGeneration;
        ms.matchSummaryStartMs = nowMs;
    });
    state->ui.showSessionView = true;

    ConfigData config = Config::Read();
    config.second_monitor_mode = false;
    config.show_match_summary = true;
    config.match_summary_seconds = 60;
    config.match_summary_x = 1496.0f;
    config.match_summary_y = 1000.0f;
    config.session_view_x = 2400.0f;
    config.session_view_y = 2.0f;

    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 720, 1.0f));
    controller.Update(config, true);
    controller.Render();

    for (const char* card : {"match-summary", "session-view"}) {
        SCOPED_TRACE(card);
        Rml::Element* element = OverlayRoot(controller)->QuerySelector(std::string("[data-card='") + card + "']");
        ASSERT_NE(element, nullptr);
        EXPECT_GE(element->GetAbsoluteLeft(), 0.0f);
        EXPECT_LE(element->GetAbsoluteLeft() + element->GetOffsetWidth(), 1280.5f);
        EXPECT_LT(element->GetAbsoluteTop(), 720.0f - 100.0f);
    }
}

TEST_F(RmlUiControllerStateTest, DragHoldClearsExpiredVisibilityDeadlineWithoutPinningShouldRender) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";

    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));

    const int64_t nowMs = RmlUiDetail::SteadyNowMs();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [nowMs](MatchState& ms) {
        ms.inMatch = true;
        ms.lastMatchStartMs = nowMs - 500;
        ms.firstCountdownOfMatchMs = nowMs;
    });

    ConfigData config = Config::Read();
    config.second_monitor_mode = false;
    config.show_lobby_ranks_overlay = true;
    for (auto& container : config.overlay_layout.containers)
        if (container.id == "lobby_ranks") container.visibility = {.mode = OverlayLayout::Visibility::AfterEvent};
    controller.Update(config, true);
    controller.Render();
    ASSERT_EQ(controller.NextVisibilityWakeMs(), std::optional<int64_t>(nowMs + 8000));
    auto* lobby = OverlayRoot(controller)->QuerySelector("[data-container='lobby_ranks']");
    ASSERT_NE(lobby, nullptr);
    ASSERT_TRUE(lobby->IsVisible());
    EXPECT_FALSE(controller.ShouldRender());

    // Start an active drag while the deadline expires in the past.
    SimulateOverlayDragStart(controller, "main_stack", 1490.0f, 0.0f);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [nowMs](MatchState& ms) {
        ms.lastMatchStartMs = nowMs - 10000;
        ms.firstCountdownOfMatchMs = nowMs - 9000;
    });
    SetVisibilityWakeMs(controller, nowMs - 1000);
    ASSERT_TRUE(controller.ShouldRender());

    // Render() runs RebuildVisibleUi, which hits the drag early-return and clears
    // the expired deadline so ShouldRender() does not stay pinned true every frame.
    controller.Render();
    EXPECT_EQ(controller.NextVisibilityWakeMs(), std::nullopt);
    EXPECT_FALSE(controller.ShouldRender());
    EXPECT_TRUE(lobby->IsVisible());

    // Ending the drag reconciles the deferred visibility change on the next Update().
    ClearOverlayDrag(controller);
    EXPECT_TRUE(WaitForHidden(controller, config, lobby));
    ASSERT_EQ(OverlayRoot(controller)->QuerySelector("[data-container='lobby_ranks']"), lobby);
}

namespace {
    struct QuickSetupPreview {
        using Id = DashboardLayout::WidgetId;
        static constexpr int width = 1600, height = 1000;
        WarpDevice warp;
        std::shared_ptr<UiState> state = std::make_shared<UiState>();
        RmlUiController controller{state, nullptr};

        void Open(bool dashboard) {
            ASSERT_TRUE(warp.Create(width, height));
            Config::Update([&](ConfigData& c) {
                c.ResetLayouts();
                c.onboarding_checklist_pending = false;
                c.ui_scale = 1.0f;
                c.second_monitor_mode = true;
                EXPECT_TRUE(LayoutPresets::Apply(c, "competitive", width, height));
                c.overlay_layout.containers = {{.id = "pair", .x = 100, .y = 64, .w = 500, .h = 500, .widgets = {Id::LiveRoster, Id::SessionStats}}};
                c.overlay_layout.disabledWidgets.clear();
                c.second_monitor_mode = dashboard;
            },
                           false);
            state->ui.showMenu = true;
            ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), width, height, 1.25f));
            controller.Update(Config::Read());
            controller.Render();
        }

        static Rml::Vector2f Point(Rml::Element* element, float y = 0.5f) {
            return element->GetAbsoluteOffset() + Rml::Vector2f(element->GetOffsetWidth() * 0.5f, element->GetOffsetHeight() * y);
        }

        void Gesture(Rml::Element* element, std::optional<Rml::Vector2f> drop = std::nullopt) {
            ASSERT_NE(element, nullptr);
            const auto at = [](Rml::Vector2f p) { return MAKELPARAM(static_cast<int>(p.x), static_cast<int>(p.y)); };
            const LPARAM start = at(Point(element));
            controller.ProcessWindowMessage(nullptr, WM_MOUSEMOVE, 0, start);
            controller.Render();
            controller.ProcessWindowMessage(nullptr, WM_LBUTTONDOWN, MK_LBUTTON, start);
            if (drop) {
                controller.ProcessWindowMessage(nullptr, WM_MOUSEMOVE, MK_LBUTTON, at(*drop));
                controller.Render();
            }
            controller.ProcessWindowMessage(nullptr, WM_LBUTTONUP, 0, drop ? at(*drop) : start);
            controller.Update(Config::Read());
            controller.Render();
            EXPECT_TRUE(state->ui.showMenu);
            EXPECT_FALSE(state->ui.dashboardLayoutEditMode);
        }
    };

    std::vector<DashboardLayout::WidgetId> SavedColumn(DashboardLayout::Zone zone) {
        const auto config = Config::Read();
        std::vector<DashboardLayout::WidgetId> ids;
        for (const auto& card : config.dashboard_layout.widgets)
            if (card.zone == zone) ids.push_back(card.id);
        return ids;
    }
}

TEST_F(RmlUiControllerStateTest, QuickSetupReordersDashboardCardsAndMovesBetweenColumns) {
    using Id = DashboardLayout::WidgetId;
    using Zone = DashboardLayout::Zone;
    QuickSetupPreview ui;
    ASSERT_NO_FATAL_FAILURE(ui.Open(true));
    auto* root = SettingsRoot(ui.controller);
    const auto roster = [&] { return root->QuerySelector(".desk [data-card='live-roster']"); };
    const auto lobby = [&] { return root->QuerySelector(".desk [data-card='lobby-ranks']"); };
    const auto session = [&] { return root->QuerySelector(".desk [data-card='session']"); };

    ASSERT_NE(lobby(), nullptr);
    ASSERT_NO_FATAL_FAILURE(ui.Gesture(roster(), ui.Point(lobby(), 0.75f)));
    EXPECT_EQ(SavedColumn(Zone::Left), (std::vector{Id::LobbyRanks, Id::LiveRoster}));
    ASSERT_NE(roster(), nullptr);
    ASSERT_NE(lobby(), nullptr);
    EXPECT_GT(roster()->GetAbsoluteTop(), lobby()->GetAbsoluteTop());

    ASSERT_NE(session(), nullptr);
    ASSERT_NO_FATAL_FAILURE(ui.Gesture(roster(), ui.Point(session(), 0.25f)));
    EXPECT_EQ(SavedColumn(Zone::Left), (std::vector{Id::LobbyRanks}));
    EXPECT_EQ(SavedColumn(Zone::Right), (std::vector{Id::RankProgress, Id::LiveRoster, Id::SessionStats, Id::LiveMatchStats}));
    ASSERT_NE(roster(), nullptr);
    ASSERT_NE(session(), nullptr);
    EXPECT_NEAR(roster()->GetAbsoluteLeft(), session()->GetAbsoluteLeft(), 1);
    EXPECT_LT(roster()->GetAbsoluteTop(), session()->GetAbsoluteTop());
    EXPECT_EQ(root->QuerySelector("[data-action='preview-hide']"), nullptr);
}

TEST_F(RmlUiControllerStateTest, QuickSetupLandingKeepsCardsGrabbableAndReturnsToIdle) {
    QuickSetupPreview ui;
    ASSERT_NO_FATAL_FAILURE(ui.Open(true));
    auto* root = SettingsRoot(ui.controller);
    auto* context = RmlContext(ui.controller);
    const auto roster = [&] { return root->QuerySelector(".desk [data-card='live-roster']"); };
    const auto lobby = [&] { return root->QuerySelector(".desk [data-card='lobby-ranks']"); };
    for (const bool motion : {true, false}) {
        SCOPED_TRACE(motion);
        context->ActivateTheme("motion", motion);
        ui.controller.Render();
        ASSERT_NE(roster(), nullptr);
        ASSERT_NE(lobby(), nullptr);
        ASSERT_NO_FATAL_FAILURE(ui.Gesture(roster(), ui.Point(lobby(), 0.75f)));
        ASSERT_NE(roster(), nullptr);
        EXPECT_GT(roster()->GetAbsoluteTop(), lobby()->GetAbsoluteTop());
        auto* face = roster()->QuerySelector(".layout-face");
        ASSERT_NE(face, nullptr);
        const auto* animation = face->GetComputedValues().animation();
        EXPECT_EQ(animation && !animation->empty(), motion);
        ASSERT_NO_FATAL_FAILURE(ui.Gesture(roster(), ui.Point(lobby(), 0.25f)));
        ASSERT_NE(roster(), nullptr);
        EXPECT_LT(roster()->GetAbsoluteTop(), lobby()->GetAbsoluteTop());
        ASSERT_TRUE(WaitForTestCondition([&] {
            ui.controller.Render();
            return !ui.controller.ShouldRender();
        }));
        EXPECT_TRUE(roster()->IsVisible(true));
        auto* label = roster()->QuerySelector(".layout-face > span");
        ASSERT_NE(label, nullptr);
        EXPECT_FLOAT_EQ(label->GetComputedValues().opacity(), 1.0f);
    }
}

TEST_F(RmlUiControllerStateTest, QuickSetupReorderKeepsLiveRowsAndSurvivesEntitlementRefresh) {
    QuickSetupPreview ui;
    ui.state->entitlements = std::make_shared<EntitlementService>(nullptr, nullptr);
    EntitlementSnapshot entitlement;
    entitlement.state = EntitlementSnapshot::State::SignedOut;
    entitlement.checkedAtUnix = 1;
    ui.state->entitlements->SetSnapshotForTesting(entitlement);
    ASSERT_NO_FATAL_FAILURE(ui.Open(true));
    auto* root = SettingsRoot(ui.controller);
    auto* dashboard = DashboardRoot(ui.controller);
    auto* stats = dashboard->QuerySelector("[data-live-widget='live-match']");
    auto* mode = root->QuerySelector("[data-setting='display_mode']");
    ASSERT_NE(stats, nullptr);
    ASSERT_NE(mode, nullptr);
    auto* roster = root->QuerySelector(".desk [data-card='live-roster']");
    auto* session = root->QuerySelector(".desk [data-card='session']");
    ASSERT_NE(roster, nullptr);
    ASSERT_NE(session, nullptr);
    auto* context = RmlContext(ui.controller);
    const auto from = ui.Point(roster), to = ui.Point(session, 0.75f);
    context->ProcessMouseMove(static_cast<int>(from.x), static_cast<int>(from.y), 0);
    context->ProcessMouseButtonDown(0, 0);
    context->ProcessMouseMove(static_cast<int>(to.x), static_cast<int>(to.y), 0);
    entitlement.checkedAtUnix = 2;
    ui.state->entitlements->SetSnapshotForTesting(entitlement);
    ui.controller.Update(Config::Read(), false);
    ui.controller.Render();
    auto* label = Document(ui.controller)->GetElementById("drag-label");
    auto* line = Document(ui.controller)->GetElementById("drag-insertion");
    ASSERT_TRUE(label && label->IsVisible(true));
    ASSERT_TRUE(line && line->IsVisible(true));
    context->ProcessMouseButtonUp(0, 0);
    ui.controller.Update(Config::Read(), true, Config::Revision());
    ui.controller.Render();
    EXPECT_FALSE(label->IsVisible(true));
    EXPECT_FALSE(line->IsVisible(true));
    EXPECT_EQ(stats, dashboard->QuerySelector("[data-live-widget='live-match']"));
    EXPECT_EQ(mode, root->QuerySelector("[data-setting='display_mode']"));
    ASSERT_NE(dashboard->QuerySelector(".dashboard-zone-right [data-live-widget='live-roster']"), nullptr);
    LiveMatchStoreTestAccess::Update(*ui.state->liveMatch, [](MatchState& match) {
        match.roster["Epic|a"] = PlayerData{.primaryId = "Epic|a", .name = "NewArrival", .team = 1};
    });
    ui.controller.Update(Config::Read(), false);
    ui.controller.Render();
    Rml::ElementList rows;
    dashboard->QuerySelectorAll(rows, ".dashboard-zone-right .player-name-text");
    std::erase_if(rows, [](auto* row) { return !row->IsVisible(true); });
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows.front()->GetInnerRML(), "NewArrival");
}

TEST_F(RmlUiControllerStateTest, DashboardDragLostCaptureAndTitleClicksLeaveLayoutUsable) {
    QuickSetupPreview ui;
    ASSERT_NO_FATAL_FAILURE(ui.Open(true));
    ui.state->ui.showMenu = false;
    ui.controller.Update(Config::Read());
    ui.controller.Render();
    auto* dashboard = DashboardRoot(ui.controller);
    const auto title = [&] { return dashboard->QuerySelector("[data-action='dashboard-drag'][data-widget='live-roster']"); };
    ASSERT_NE(title(), nullptr);
    auto* original = title();
    const auto at = [](Rml::Vector2f p) { return MAKELPARAM(static_cast<int>(p.x), static_cast<int>(p.y)); };
    const auto start = at(ui.Point(original));
    const auto revision = Config::Revision();
    for (const auto message : {WM_LBUTTONUP, WM_CAPTURECHANGED, WM_KILLFOCUS, WM_CANCELMODE}) {
        SCOPED_TRACE(message);
        ui.controller.ProcessWindowMessage(nullptr, WM_MOUSEMOVE, 0, start);
        ui.controller.ProcessWindowMessage(nullptr, WM_LBUTTONDOWN, MK_LBUTTON, start);
        if (message != WM_LBUTTONUP) {
            ui.controller.ProcessWindowMessage(nullptr, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(900, 190));
            ui.controller.Render();
            EXPECT_TRUE(Document(ui.controller)->GetElementById("drag-label")->IsVisible(true));
        }
        ui.controller.ProcessWindowMessage(nullptr, message, 0, start);
        ui.controller.Update(Config::Read(), false);
        ui.controller.Render();
        EXPECT_EQ(Config::Revision(), revision);
        EXPECT_EQ(title(), original);
        EXPECT_FALSE(Document(ui.controller)->GetElementById("drag-label")->IsVisible(true));
        EXPECT_EQ(dashboard->QuerySelector(".dragging"), nullptr);
    }
    ui.state->ui.dashboardLayoutEditMode = true;
    ui.controller.Update(Config::Read(), false);
    ui.controller.Render();
    EXPECT_NE(dashboard->QuerySelector(".dashboard-drop-slot"), nullptr);
}

TEST_F(RmlUiControllerStateTest, QuickSetupDroppingOnSelfOrOutsideDoesNotMoveOrSelect) {
    QuickSetupPreview ui;
    ASSERT_NO_FATAL_FAILURE(ui.Open(true));
    auto* root = SettingsRoot(ui.controller);
    auto* map = root->QuerySelector(".layout-map.desk");
    auto* card = root->QuerySelector(".desk [data-card='live-roster']");
    ASSERT_NE(map, nullptr);
    ASSERT_NE(card, nullptr);
    const auto outside = ui.Point(map, 0) - Rml::Vector2f(0, 12);
    const auto left = SavedColumn(DashboardLayout::Zone::Left);
    const auto start = ui.Point(card);
    for (auto point : {start + Rml::Vector2f(14, 0), outside}) {
        ASSERT_NO_FATAL_FAILURE(ui.Gesture(root->QuerySelector(".desk [data-card='live-roster']"), point));
        EXPECT_EQ(SavedColumn(DashboardLayout::Zone::Left), left);
        auto* dropped = root->QuerySelector(".desk [data-card='live-roster']");
        ASSERT_NE(dropped, nullptr);
        EXPECT_NEAR(ui.Point(dropped).x, start.x, 1);
        EXPECT_NEAR(ui.Point(dropped).y, start.y, 1);
        EXPECT_EQ(root->QuerySelector("[data-action='preview-hide']"), nullptr);
    }
}

TEST_F(RmlUiControllerStateTest, QuickSetupHidesAndRestoresOnlyOnTheCurrentDisplay) {
    using Id = DashboardLayout::WidgetId;
    for (bool dashboard : {false, true}) {
        SCOPED_TRACE(dashboard);
        QuickSetupPreview ui;
        ASSERT_NO_FATAL_FAILURE(ui.Open(dashboard));
        auto* root = SettingsRoot(ui.controller);
        const auto roster = [&] { return root->QuerySelector(".layout-map [data-card='live-roster']"); };
        ASSERT_NO_FATAL_FAILURE(ui.Gesture(roster()));
        ASSERT_NO_FATAL_FAILURE(ui.Gesture(root->QuerySelector(".layout-caption [data-action='preview-hide']")));
        const auto hidden = Config::Read();
        EXPECT_FALSE(WidgetSettings::Enabled(hidden, Id::LiveRoster, dashboard));
        EXPECT_TRUE(WidgetSettings::Enabled(hidden, Id::LiveRoster, !dashboard));
        EXPECT_EQ(roster(), nullptr);
        EXPECT_NE(root->QuerySelector(".layout-map [data-card='session']"), nullptr);

        ASSERT_NO_FATAL_FAILURE(ui.Gesture(root->QuerySelector("[data-action='preview-hidden']")));
        auto* restore = root->QuerySelector("[data-action='preview-restore'][data-card='live-roster']");
        ASSERT_NE(restore, nullptr);
        EXPECT_NE(restore->GetInnerRML().find("Roster"), std::string::npos);
        ASSERT_NO_FATAL_FAILURE(ui.Gesture(restore));
        const auto restored = Config::Read();
        EXPECT_TRUE(WidgetSettings::Enabled(restored, Id::LiveRoster, dashboard));
        EXPECT_TRUE(WidgetSettings::Enabled(restored, Id::LiveRoster, !dashboard));
        EXPECT_NE(roster(), nullptr);
        EXPECT_EQ(SavedColumn(DashboardLayout::Zone::Left), (std::vector{Id::LiveRoster, Id::LobbyRanks}));
        ASSERT_EQ(restored.overlay_layout.containers.size(), 1u);
        EXPECT_EQ(restored.overlay_layout.containers.front().widgets, (std::vector{Id::LiveRoster, Id::SessionStats}));
    }
}

TEST_F(RmlUiControllerStateTest, QuickSetupCompactCardSelectionNeverMovesTheLayout) {
    using Id = DashboardLayout::WidgetId;
    for (bool dashboard : {false, true}) {
        SCOPED_TRACE(dashboard);
        QuickSetupPreview ui;
        ASSERT_NO_FATAL_FAILURE(ui.Open(dashboard));
        if (!dashboard) {
            Config::Update([](ConfigData& c) {
                c.overlay_layout.containers.front().widgets = {Id::DemoTracker, Id::StreaksStats};
                c.show_demo_tracker_overlay = true;
                c.show_streaks_stats = true;
            },
                           false);
        }
        ui.controller.Resize(800, 600, 1.25f);
        ui.controller.Update(Config::Read(), true);
        ui.controller.Render();

        auto* root = SettingsRoot(ui.controller);
        auto* hint = root->QuerySelector(".quick-setup .layout-hint");
        ASSERT_TRUE(hint && hint->IsVisible(true));
        EXPECT_NE(hint->GetInnerRML().find("Position cards"), std::string::npos);
        auto* position = root->QuerySelector(dashboard ? ".layout-tools [data-action='dashboard-edit']"
                                                       : ".layout-tools [data-action='overlay-edit-toggle']");
        ASSERT_TRUE(position && position->IsVisible(true));
        const auto revision = Config::Revision();
        const auto first = [&] { return root->QuerySelector(dashboard ? ".desk [data-card='live-roster']" : ".game [data-card='demos']"); };
        const auto second = [&] { return root->QuerySelector(dashboard ? ".desk [data-card='session']" : ".game [data-card='streaks']"); };
        ASSERT_NE(first(), nullptr);
        ASSERT_NE(second(), nullptr);
        for (auto* card : {first(), second()}) {
            EXPECT_GE(card->GetOffsetHeight(), 39);
            EXPECT_GE(card->GetOffsetWidth(), 39);
        }
        ASSERT_NO_FATAL_FAILURE(ui.Gesture(first(), ui.Point(first()) + Rml::Vector2f(3, 0)));
        EXPECT_EQ(Config::Revision(), revision);
        EXPECT_EQ(root->QuerySelector(".layout-block.selected"), first());
        EXPECT_NE(root->QuerySelector(".layout-selection [data-action='edit-card']"), nullptr);
        if (!dashboard) EXPECT_NE(root->QuerySelector(".layout-selection [data-action='preview-undock']"), nullptr);
        ASSERT_NO_FATAL_FAILURE(ui.Gesture(first(), ui.Point(second())));
        EXPECT_EQ(Config::Revision(), revision);
        ASSERT_NO_FATAL_FAILURE(ui.Gesture(second()));
        EXPECT_EQ(root->QuerySelector(".layout-block.selected"), second());
        EXPECT_EQ(Config::Revision(), revision);
    }
}

TEST_F(RmlUiControllerStateTest, QuickSetupScalesOverlayDragAndKeepsTheStackTogether) {
    QuickSetupPreview ui;
    ASSERT_NO_FATAL_FAILURE(ui.Open(false));
    auto* root = SettingsRoot(ui.controller);
    auto* map = root->QuerySelector(".layout-map.game");
    auto* session = root->QuerySelector(".game [data-card='session']");
    const auto roster = [&] { return root->QuerySelector(".game [data-card='live-roster']"); };
    ASSERT_NE(map, nullptr);
    ASSERT_NE(session, nullptr);
    ASSERT_NE(roster(), nullptr);
    const auto start = ui.Point(roster());
    const Rml::Vector2f delta(48, 26);
    const float expectedX = 100 + delta.x * ui.width / map->GetClientWidth();
    const float expectedY = 64 + delta.y * ui.height / map->GetClientHeight();
    ASSERT_NO_FATAL_FAILURE(ui.Gesture(session, ui.Point(session) + delta));

    const auto saved = Config::Read();
    ASSERT_EQ(saved.overlay_layout.containers.size(), 1u);
    const auto& stack = saved.overlay_layout.containers.front();
    EXPECT_NEAR(stack.x, expectedX, 1);
    EXPECT_NEAR(stack.y, expectedY, 1);
    ASSERT_NE(roster(), nullptr);
    EXPECT_NEAR(ui.Point(roster()).x, start.x + delta.x, 1);
    EXPECT_NEAR(ui.Point(roster()).y, start.y + delta.y, 1);
    EXPECT_EQ(root->QuerySelector("[data-action='preview-hide']"), nullptr);
}

TEST_F(RmlUiControllerStateTest, QuickSetupSnapsPanelsAndOnlyDocksOnShiftDrag) {
    using Id = DashboardLayout::WidgetId;
    QuickSetupPreview ui;
    ASSERT_NO_FATAL_FAILURE(ui.Open(false));
    Config::Update([](ConfigData& c) {
        c.overlay_layout.containers = {
            {.id = "one", .x = 120, .y = 100, .w = 350, .h = 240, .widgets = {Id::SessionStats}},
            {.id = "two", .x = 1020, .y = 360, .w = 350, .h = 240, .widgets = {Id::DemoTracker}}};
        c.show_demo_tracker_overlay = true;
        c.overlay_layout.containers.front().visibility.mode = OverlayLayout::Visibility::MenusOnly;
        c.overlay_layout.widgetVisibility.clear();
    },
                   false);
    ui.controller.Update(Config::Read(), true);
    ui.controller.Render();
    auto* root = SettingsRoot(ui.controller);
    const auto source = [&] { return root->QuerySelector(".game [data-card='session']"); };
    const auto target = [&] { return root->QuerySelector(".game [data-card='demos']"); };
    ASSERT_NE(source(), nullptr);
    ASSERT_NE(target(), nullptr);
    auto* map = root->QuerySelector(".layout-map.game");
    ASSERT_NE(map, nullptr);
    ASSERT_NO_FATAL_FAILURE(ui.Gesture(source(), ui.Point(map, 0) - Rml::Vector2f(map->GetClientWidth() * 0.5f - 2, -2)));
    EXPECT_FLOAT_EQ(Config::Read().overlay_layout.containers.front().x, 0);
    EXPECT_FLOAT_EQ(Config::Read().overlay_layout.containers.front().y, 0);

    map = root->QuerySelector(".layout-map.game");
    ASSERT_NO_FATAL_FAILURE(ui.Gesture(source(), ui.Point(map, 1) + Rml::Vector2f(map->GetClientWidth() * 0.5f - 2, -2)));
    const auto saved = Config::Read();
    EXPECT_TRUE(saved.overlay_layout.containers.front().alignRight);
    EXPECT_TRUE(saved.overlay_layout.containers.front().alignBottom);
    auto* live = OverlayRoot(ui.controller)->QuerySelector("[data-container='one']");
    ASSERT_NE(live, nullptr);
    EXPECT_NEAR(live->GetAbsoluteLeft() + live->GetOffsetWidth(), ui.width, 1);
    EXPECT_NEAR(live->GetAbsoluteTop() + live->GetOffsetHeight(), ui.height, 1);

    const auto beside = target()->GetAbsoluteOffset() + Rml::Vector2f(3 - source()->GetOffsetWidth() / 2, source()->GetOffsetHeight() / 2 + 2);
    ASSERT_NO_FATAL_FAILURE(ui.Gesture(source(), beside));
    ASSERT_EQ(Config::Read().overlay_layout.containers.size(), 2u);
    EXPECT_NEAR(source()->GetAbsoluteLeft() + source()->GetOffsetWidth(), target()->GetAbsoluteLeft(), 1);
    EXPECT_NEAR(source()->GetAbsoluteTop(), target()->GetAbsoluteTop(), 1);

    auto* context = RmlContext(ui.controller);
    const auto start = ui.Point(source()), end = ui.Point(target(), 0.75f);
    context->ProcessMouseMove(static_cast<int>(start.x), static_cast<int>(start.y), Rml::Input::KM_SHIFT);
    context->ProcessMouseButtonDown(0, Rml::Input::KM_SHIFT);
    context->ProcessMouseMove(static_cast<int>(end.x), static_cast<int>(end.y), Rml::Input::KM_SHIFT);
    context->ProcessMouseButtonUp(0, Rml::Input::KM_SHIFT);
    ui.controller.Update(Config::Read());
    ui.controller.Render();
    const auto docked = Config::Read();
    ASSERT_EQ(docked.overlay_layout.containers.size(), 1u);
    EXPECT_EQ(docked.overlay_layout.containers.front().widgets, (std::vector{Id::DemoTracker, Id::SessionStats}));
    EXPECT_EQ(OverlayLayout::GetWidgetVisibility(docked.overlay_layout, Id::SessionStats).mode, OverlayLayout::Visibility::MenusOnly);
    ASSERT_NO_FATAL_FAILURE(ui.Gesture(source()));
    ASSERT_NO_FATAL_FAILURE(ui.Gesture(root->QuerySelector("[data-action='preview-undock']")));
    const auto split = Config::Read();
    ASSERT_EQ(split.overlay_layout.containers.size(), 2u);
    EXPECT_EQ(split.overlay_layout.containers.back().widgets, (std::vector{Id::SessionStats}));
    EXPECT_EQ(OverlayLayout::GetWidgetVisibility(split.overlay_layout, Id::SessionStats).mode, OverlayLayout::Visibility::MenusOnly);
}

TEST_F(RmlUiControllerStateTest, OverlayStockPanelsStayFlushWhenDroppedAtLegacy1080pCoordinates) {
    WarpDevice warp;
    if (!warp.Create(1920, 1080)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) {
        c.ResetLayouts();
        c.ui_scale = 1;
        c.second_monitor_mode = false;
        c.onboarding_checklist_pending = false;
        c.show_demo_tracker_overlay = true;
    },
                   false);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1920, 1080, 1.0f));
    controller.Update(Config::Read());
    controller.Render();
    const auto roster = [&] { return OverlayRoot(controller)->QuerySelector(".overlay-card[data-container='main_stack']"); };
    const auto demos = [&] { return OverlayRoot(controller)->QuerySelector(".overlay-card[data-container='demo_tracker']"); };
    const auto drag = [&](int x, int y, int dx, int dy) {
        controller.ProcessWindowMessage(nullptr, WM_MOUSEMOVE, 0, MAKELPARAM(x, y));
        controller.ProcessWindowMessage(nullptr, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, y));
        controller.ProcessWindowMessage(nullptr, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(x + dx, y + dy));
        controller.Render();
        controller.ProcessWindowMessage(nullptr, WM_LBUTTONUP, 0, MAKELPARAM(x + dx, y + dy));
        controller.Update(Config::Read(), true, Config::Revision());
        controller.Render();
    };
    ASSERT_NE(roster(), nullptr);
    ASSERT_GT(roster()->GetAbsoluteTop(), 0);
    auto* block = SettingsRoot(controller)->QuerySelector(".game [data-card='live-roster']");
    ASSERT_NE(block, nullptr);
    const auto center = QuickSetupPreview::Point(block);
    drag(static_cast<int>(center.x), static_cast<int>(center.y), 8, -8);
    ASSERT_NE(roster(), nullptr);
    EXPECT_NEAR(roster()->GetAbsoluteLeft() + roster()->GetOffsetWidth(), 1920, 1);
    EXPECT_FLOAT_EQ(roster()->GetAbsoluteTop(), 0);
    auto* stack = SettingsRoot(controller)->QuerySelector(".game [data-container='main_stack']");
    ASSERT_NE(stack, nullptr);
    EXPECT_FLOAT_EQ(stack->GetAttribute("data-y", -1.0f), 0);

    ASSERT_NE(demos(), nullptr);
    const int x = static_cast<int>(demos()->GetAbsoluteLeft());
    const int y = static_cast<int>(demos()->GetAbsoluteTop());
    drag(x + 30, y + 10, 1260 - x, -y);
    controller.Update(Config::Read(), true);
    controller.Render();
    ASSERT_NE(demos(), nullptr);
    EXPECT_FLOAT_EQ(demos()->GetAbsoluteTop(), 0);
    EXPECT_NEAR(demos()->GetAbsoluteLeft() + demos()->GetOffsetWidth(), roster()->GetAbsoluteLeft(), 1);
    EXPECT_FLOAT_EQ(roster()->GetAbsoluteTop(), 0);
}

TEST_F(RmlUiControllerStateTest, OverlayPositioningSnapsToEdgesAndNeighboursWithoutMergingOnOrdinaryDrop) {
    using Id = DashboardLayout::WidgetId;
    WarpDevice warp;
    if (!warp.Create(1280, 720)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) {
        c.second_monitor_mode = false;
        c.ui_scale = 1;
        c.show_demo_tracker_overlay = true;
        c.overlay_layout.disabledWidgets.clear();
        c.overlay_layout.containers = {
            {.id = "first", .x = 30, .y = 50, .w = 300, .widgets = {Id::SessionStats}},
            {.id = "second", .x = 680, .y = 235, .w = 320, .widgets = {Id::DemoTracker}}};
    },
                   false);
    auto state = std::make_shared<UiState>();
    state->ui.dashboardLayoutEditMode = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 720, 1.0f));
    controller.Update(Config::Read());
    controller.Render();
    auto* root = OverlayRoot(controller);
    const auto source = [&] { return root->QuerySelector("[data-container='first']"); };
    auto* context = RmlContext(controller);
    const auto move = [&](int x, int y, int keys = 0, int gripY = 12) {
        auto* card = source();
        ASSERT_NE(card, nullptr);
        context->ProcessMouseMove(static_cast<int>(card->GetAbsoluteLeft()) + 12, static_cast<int>(card->GetAbsoluteTop()) + gripY, keys);
        context->ProcessMouseButtonDown(0, keys);
        context->ProcessMouseMove(x + 12, y + gripY, keys);
        context->ProcessMouseButtonUp(0, keys);
        controller.Update(Config::Read());
        controller.Render();
    };
    ASSERT_NO_FATAL_FAILURE(move(4, 3));
    ASSERT_NE(source(), nullptr);
    EXPECT_FLOAT_EQ(source()->GetAbsoluteLeft(), 0);
    EXPECT_FLOAT_EQ(source()->GetAbsoluteTop(), 0);
    ASSERT_NO_FATAL_FAILURE(move(978, 718 - static_cast<int>(source()->GetOffsetHeight())));
    ASSERT_NE(source(), nullptr);
    EXPECT_NEAR(source()->GetAbsoluteLeft() + source()->GetOffsetWidth(), 1280, 1);
    EXPECT_NEAR(source()->GetAbsoluteTop() + source()->GetOffsetHeight(), 720, 1);
    ASSERT_NO_FATAL_FAILURE(move(383, 230));
    ASSERT_NE(source(), nullptr);
    EXPECT_NEAR(source()->GetAbsoluteLeft() + source()->GetOffsetWidth(), 680, 1);
    EXPECT_NEAR(source()->GetAbsoluteTop(), 235, 1);
    ASSERT_NO_FATAL_FAILURE(move(701, 240));
    ASSERT_EQ(Config::Read().overlay_layout.containers.size(), 2u);
    ASSERT_NO_FATAL_FAILURE(move(300, 400, 0, static_cast<int>(source()->GetOffsetHeight()) - 12));
    EXPECT_NEAR(source()->GetAbsoluteLeft(), 300, 1);
    ASSERT_NO_FATAL_FAILURE(move(690, 245, Rml::Input::KM_SHIFT));
    EXPECT_EQ(Config::Read().overlay_layout.containers.size(), 1u);
}

TEST_F(RmlUiControllerStateTest, SettingsPageMotionNeverDelaysNavigationOrReplaysOnRefresh) {
    QuickSetupPreview ui;
    ASSERT_NO_FATAL_FAILURE(ui.Open(false));
    auto* settings = SettingsRoot(ui.controller);
    auto* context = RmlContext(ui.controller);
    for (bool motion : {true, false}) {
        SCOPED_TRACE(motion);
        context->ActivateTheme("motion", motion);
        ui.controller.Render();
        ASSERT_NO_FATAL_FAILURE(ui.Gesture(settings->QuerySelector("[data-action='settings-more']")));
        auto* destination = settings->QuerySelector(".settings-destination[data-page='12']");
        ASSERT_NE(destination, nullptr);
        ASSERT_NO_FATAL_FAILURE(ui.Gesture(destination));
        ASSERT_NE(settings->QuerySelector("[data-setting='streaming_enabled']"), nullptr);
        ASSERT_NO_FATAL_FAILURE(ui.Gesture(settings->QuerySelector(".settings-nav [data-page='6']")));
        ASSERT_NE(settings->QuerySelector(".layout-map.game"), nullptr);
        context->ProcessMouseMove(0, 0, 0);
        ASSERT_TRUE(WaitForTestCondition([&] {
            ui.controller.Render();
            return !ui.controller.ShouldRender();
        }));
        RefreshSettings(ui.controller);
        EXPECT_FALSE(ui.controller.ShouldRender());
        EXPECT_NE(settings->QuerySelector(".settings-nav .active[data-page='6']"), nullptr);
    }
}

TEST_F(RmlUiControllerStateTest, SettingsMotionRespectsReducedMotionWhileControlsStayInteractive) {
    QuickSetupPreview ui;
    ASSERT_NO_FATAL_FAILURE(ui.Open(false));
    SetSettingsPage(ui.controller, 6);
    ui.controller.Update(Config::Read(), true);
    ui.controller.Render();
    auto* settings = SettingsRoot(ui.controller);
    Click(ui.controller, settings->QuerySelector("[data-action='toggle-card-details']"));
    auto* context = RmlContext(ui.controller);
    for (bool animate : {true, false}) {
        context->ActivateTheme("motion", animate);
        ui.controller.Render();
        auto* toggle = settings->QuerySelector("[data-setting='widget_vis_hide_replay:live-roster']");
        ASSERT_NE(toggle, nullptr);
        auto* thumb = toggle->GetParentNode()->QuerySelector(".toggle-thumb");
        ASSERT_NE(thumb, nullptr);
        const auto* transitions = thumb->GetComputedValues().transition();
        const bool slides = transitions && std::ranges::any_of(transitions->transitions, [](const auto& t) {
                                return t.id == Rml::PropertyId::Transform && t.duration > 0;
                            });
        EXPECT_EQ(slides, animate);
        const bool before = toggle->HasAttribute("checked");
        toggle->Click();
        EXPECT_NE(OverlayLayout::GetWidgetVisibility(Config::Read().overlay_layout, DashboardLayout::WidgetId::LiveRoster).hideDuringReplay, before);
        ui.controller.Update(Config::Read(), true, Config::Revision());
        ui.controller.Render();
    }
}

TEST_F(RmlUiControllerStateTest, CardsOverviewOpensTheChosenCardForEditing) {
    QuickSetupPreview ui;
    ASSERT_NO_FATAL_FAILURE(ui.Open(false));
    SetSettingsPage(ui.controller, 6);
    ui.controller.Update(Config::Read(), true);
    ui.controller.Render();
    auto* root = SettingsRoot(ui.controller);
    ASSERT_NE(root->QuerySelector(".layout-map.game"), nullptr);
    ASSERT_NO_FATAL_FAILURE(ui.Gesture(root->QuerySelector(".card-member [data-card='session']")));
    auto* timing = root->QuerySelector("[data-setting='widget_vis_mode:session']");
    ASSERT_NE(timing, nullptr);
    EXPECT_EQ(RmlContext(ui.controller)->GetFocusElement(), timing);
}

TEST_F(RmlUiControllerStateTest, DisplayCardToggleWorksWithoutLayoutEditingAndKeepsPlacement) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) { c.overlay_layout.containers.clear(); }, false);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read());
    SetSettingsPage(controller, 6);
    controller.Update(Config::Read(), true);
    controller.Render();
    auto* details = SettingsRoot(controller)->QuerySelector("[data-action='toggle-card-details']");
    ASSERT_NE(details, nullptr);
    Click(controller, details);
    auto* toggle = SettingsRoot(controller)->QuerySelector("[data-setting='widget_enabled:mmr-graph']");
    ASSERT_NE(toggle, nullptr);
    Rml::Dictionary parameters;
    parameters["checked"] = true;
    toggle->DispatchEvent("change", parameters);
    controller.Update(Config::Read());
    EXPECT_FALSE(state->ui.dashboardLayoutEditMode);
    ASSERT_TRUE(WidgetSettings::Enabled(Config::Read(), DashboardLayout::WidgetId::MmrGraph, false));
    const auto saved = Config::Read().overlay_layout.containers.front();
    details = SettingsRoot(controller)->QuerySelector("[data-action='toggle-card-details']");
    ASSERT_NE(details, nullptr);
    Click(controller, details);
    EXPECT_NE(SettingsRoot(controller)->GetInnerRML().find("MMR Graph"), std::string::npos);
    auto* position = SettingsRoot(controller)->QuerySelector("[data-action='overlay-edit-toggle']");
    ASSERT_NE(position, nullptr);
    Click(controller, position);
    EXPECT_TRUE(state->ui.dashboardLayoutEditMode);
    EXPECT_FALSE(state->ui.showMenu);
    EXPECT_TRUE(controller.WantsAttention());
    EXPECT_TRUE(controller.WantsInteraction());
    auto* done = OverlayRoot(controller)->QuerySelector("[data-action='finish-position']");
    ASSERT_NE(done, nullptr);
    Click(controller, done);
    EXPECT_FALSE(state->ui.dashboardLayoutEditMode);
    EXPECT_FALSE(controller.WantsAttention());
    EXPECT_FALSE(controller.WantsInteraction());
    controller.OpenSettings();
    controller.OpenSettings();
    EXPECT_TRUE(state->ui.showMenu);
    EXPECT_TRUE(controller.WantsAttention());
    controller.Update(Config::Read());
    details = SettingsRoot(controller)->QuerySelector("[data-action='toggle-card-details']");
    ASSERT_NE(details, nullptr);
    Click(controller, details);
    toggle = SettingsRoot(controller)->QuerySelector("[data-setting='widget_enabled:mmr-graph']");
    ASSERT_NE(toggle, nullptr);
    parameters["checked"] = false;
    toggle->DispatchEvent("change", parameters);
    controller.Update(Config::Read());
    EXPECT_FALSE(WidgetSettings::Enabled(Config::Read(), DashboardLayout::WidgetId::MmrGraph, false));
    EXPECT_EQ(Config::Read().overlay_layout.containers.front().id, saved.id);
    EXPECT_FLOAT_EQ(Config::Read().overlay_layout.containers.front().x, saved.x);
    EXPECT_FALSE(state->ui.dashboardLayoutEditMode);
}
