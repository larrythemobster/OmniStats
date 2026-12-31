#include "RmlUiControllerStateFixture.hpp"
#include "../LiveMatchStoreTestAccess.hpp"

TEST_F(RmlUiControllerStateTest, CameraPresetSearchOpensAccountsWithImportAndExportControls) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(Config::Read(), true);
    controller.Render();
    auto* root = SettingsRoot(controller);
    ASSERT_NE(root, nullptr);
    auto* search = root->QuerySelector("[data-setting='settings_search']");
    ASSERT_NE(search, nullptr);
    ASSERT_TRUE(search->Focus());
    for (const char ch : std::string_view("camera preset")) {
        controller.ProcessWindowMessage(nullptr, WM_CHAR, static_cast<WPARAM>(ch), 0);
    }
    controller.Update(Config::Read(), false);
    controller.Render();
    Rml::ElementList links;
    root->QuerySelectorAll(links, ".settings-nav button");
    ASSERT_EQ(links.size(), 1u);
    EXPECT_EQ(links.front()->GetInnerRML(), "Accounts");
    Click(controller, links.front());
    controller.Update(Config::Read(), true);
    controller.Render();
    const auto* presence = root->QuerySelector("[data-setting='discord_rpc_enabled']");
    EXPECT_EQ(presence != nullptr, OMNISTATS_ENABLE_DISCORD != 0);
    for (const auto* selector : {"button[data-action='camera-preset-export']", "button[data-action='camera-preset-import']"}) {
        auto* button = root->QuerySelector(selector);
        ASSERT_NE(button, nullptr) << selector;
        EXPECT_FALSE(button->HasAttribute("disabled"));
        EXPECT_GT(button->GetOffsetWidth(), 0.0f);
    }

    if (const char* directory = std::getenv("OMNISTATS_CAPTURE_DIR"); directory && *directory) {
        std::filesystem::create_directories(directory);
        const auto filename = std::filesystem::path(directory) / "camera-presets.png";
        std::string error;
        EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, 1200, 900, 0.0f, filename.wstring(), error)) << error;
    }
}

TEST_F(RmlUiControllerStateTest, ExternalSettingsCloseClearsSensitiveTransientUiState) {
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());

    SetSettingsTransientState(controller);
    ASSERT_TRUE(HasSettingsTransientState(controller));
    state->ui.showMenu = false;
    controller.Update(Config::Read());

    EXPECT_FALSE(HasSettingsTransientState(controller));
}

TEST_F(RmlUiControllerStateTest, SettingsOpenKeepsLegacyOverlayMoveWithoutEnablingDockEditMode) {
    ConfigData config = Config::Read();
    ASSERT_FALSE(config.overlay_layout.containers.empty());

    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    state->ui.dashboardLayoutEditMode = false;
    RmlUiController controller(state, nullptr);
    controller.Update(config);

    const std::string html = RenderOverlayContainer(controller, config.overlay_layout.containers.front(), false);
    EXPECT_NE(html.find("data-action='overlay-drag'"), std::string::npos);
    EXPECT_EQ(html.find("data-action='overlay-resize'"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, LiveTelemetryDoesNotInvalidateOpenSettingsDom) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    ConfigData config = Config::Read();
    state->ui.showMenu = true;

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        PlayerData local;
        local.primaryId = "Epic|local";
        local.name = "Local Player";
        local.team = 0;
        local.fetched = true;
        local.mmr = 1200;
        local.playlists["2v2"] = 1200;
        local.playlistTiers["2v2"] = "Diamond I Division I";
        ms.myPrimaryId = local.primaryId;
        ms.roster[local.primaryId] = local;
    });

    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(config);
    controller.Render();
    auto* behavior = SettingsRoot(controller)->QuerySelector("[data-action='settings-more']");
    ASSERT_NE(behavior, nullptr);
    Click(controller, behavior);
    controller.Render();
    auto* before = SettingsRoot(controller)->QuerySelector("[data-setting='require_rl_focus']");
    ASSERT_NE(before, nullptr);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.currentMatch.goals += 1;
        ms.currentMatch.shots += 2;
        ms.sessionTotals.goals += 1;
    });
    controller.Update(config);
    controller.Render();
    EXPECT_EQ(SettingsRoot(controller)->QuerySelector("[data-setting='require_rl_focus']"), before);
}

TEST_F(RmlUiControllerStateTest, ChangingUiScaleSelectDoesNotCrashOrCorruptState) {
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);

    ConfigData config = Config::Read();
    config.ui_scale = 1.0f;
    controller.Update(config);

    // Verify switching ui_scale through different options including 0.85
    config.ui_scale = 0.85f;
    EXPECT_NO_THROW(controller.Update(config));
    EXPECT_FLOAT_EQ(GetConfigUiScale(controller), 0.85f);

    config.ui_scale = 0.75f;
    EXPECT_NO_THROW(controller.Update(config));
    EXPECT_FLOAT_EQ(GetConfigUiScale(controller), 0.75f);

    config.ui_scale = 1.0f;
    EXPECT_NO_THROW(controller.Update(config));
    EXPECT_FLOAT_EQ(GetConfigUiScale(controller), 1.0f);
}

// App text size scales the card contents, so the card box must scale with it.
// When it did not, low scales left dead space inside a full-size box (shrinking
// the screen area a card could be dragged into) and high scales overflowed it.
TEST_F(RmlUiControllerStateTest, OverlayCardGeometryFollowsUiScale) {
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
        OverlayLayout::ContainerConfig container;
        c.overlay_layout.disabledWidgets.clear();
        container.id = "scaled";
        container.x = 0.0f;
        container.y = 0.0f;
        container.w = 600.0f;
        container.h = 400.0f;
        container.widgets = {DashboardLayout::WidgetId::SessionStats};
        c.overlay_layout.containers.push_back(container);
    },
                   true);

    auto state = std::make_shared<UiState>();
    state->SetOverlayVisible(true);
    state->ui.dashboardLayoutEditMode = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(hwnd, device.Get(), context.Get(), 1920, 1080, 1.0f));

    const auto renderedSize = [&](float scale) {
        ConfigData config = Config::Read();
        config.ui_scale = scale;
        controller.Update(config);
        controller.Render();
        auto* card = OverlayRoot(controller)->QuerySelector("[data-container='scaled']");
        EXPECT_NE(card, nullptr) << "scale " << scale;
        return card ? Rml::Vector2f(card->GetOffsetWidth(), card->GetOffsetHeight()) : Rml::Vector2f(0.0f, 0.0f);
    };

    // Height auto-fits the visible widgets outside edit mode; both the explicit
    // width and the auto height must track the text size.
    const Rml::Vector2f full = renderedSize(1.0f);
    EXPECT_NEAR(full.x, 600.0f, 1.0f);
    EXPECT_GT(full.y, 1.0f);

    const Rml::Vector2f reducedSize = renderedSize(0.75f);
    EXPECT_NEAR(reducedSize.x, 450.0f, 1.0f);
    EXPECT_NEAR(reducedSize.y, full.y * 0.75f, 2.0f);

    const Rml::Vector2f large = renderedSize(1.5f);
    EXPECT_NEAR(large.x, 900.0f, 1.0f);
    EXPECT_NEAR(large.y, full.y * 1.5f, 2.0f);
    DestroyWindow(hwnd);
}

TEST_F(RmlUiControllerStateTest, DpiChangeRebuildsOverlayGeometry) {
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
        c.ui_scale = 1.0f;
        c.overlay_layout.containers.clear();
        OverlayLayout::ContainerConfig container;
        c.overlay_layout.disabledWidgets.clear();
        container.id = "dpi-test";
        container.x = 120.0f;
        container.y = 80.0f;
        container.w = 600.0f;
        container.h = 400.0f;
        container.widgets = {DashboardLayout::WidgetId::SessionStats};
        c.overlay_layout.containers.push_back(container);
    },
                   true);
    auto state = std::make_shared<UiState>();
    state->SetOverlayVisible(true);
    state->ui.dashboardLayoutEditMode = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(hwnd, device.Get(), context.Get(), 1920, 1080, 1.0f));
    controller.Render();
    controller.SetDpiScale(1.5f);
    controller.Render();
    auto* card = OverlayRoot(controller)->QuerySelector("[data-container='dpi-test']");
    ASSERT_NE(card, nullptr);
    EXPECT_NEAR(card->GetAbsoluteLeft(), 120.0f, 1.0f);
    EXPECT_NEAR(card->GetAbsoluteTop(), 80.0f, 1.0f);
    DestroyWindow(hwnd);
}

// Picking a scale in the `<select>` writes the new value into the controller's
// config and defers the rest of the work to avoid a use-after-free inside
// WidgetDropDown. The deferred pass still has to push the new ratio into the
// RmlUi context: when it did not, text rendered at the old scale while every
// card position was computed for the new one, throwing cards off screen.
TEST_F(RmlUiControllerStateTest, DeferredScaleChangeUpdatesContextRatio) {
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

    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(hwnd, device.Get(), context.Get(), 1920, 1080, 1.0f));

    ConfigData config = Config::Read();
    config.ui_scale = 1.0f;
    controller.Update(config);
    ASSERT_FLOAT_EQ(RmlContext(controller)->GetDensityIndependentPixelRatio(), 1.0f);

    // Simulate the deferred `<select>` path: the new scale lands in config
    // without anyone calling SetDpiScale.
    Config::Update([](ConfigData& c) { c.ui_scale = 1.5f; }, true);
    config = Config::Read();
    controller.Update(config);
    EXPECT_FLOAT_EQ(RmlContext(controller)->GetDensityIndependentPixelRatio(), 1.5f);

    DestroyWindow(hwnd);
}

// Each font role must restyle only its own text, including the UI-font header
// cells nested over mono columns, and a font that is not installed must fall
// back to the packaged default instead of rendering nothing.
TEST_F(RmlUiControllerStateTest, FontRolesApplyIndependentlyAndFallBack) {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL featureLevel;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                 &device, &featureLevel, &context))) {
        GTEST_SKIP() << "WARP D3D11 device unavailable";
    }
    HWND hwnd = CreateWindowExA(0, "STATIC", "test", WS_POPUP, 0, 0, 1280, 720, nullptr, nullptr,
                                GetModuleHandle(nullptr), nullptr);
    ASSERT_NE(hwnd, nullptr);

    Config::Update([](ConfigData& c) { c.ResetFonts(); }, true);
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    db->AsyncLoadPlayerNotes();
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto notes = db->GetPlayerNotesSnapshot();
        return notes && notes->loaded;
    }));
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(hwnd, device.Get(), context.Get(), 1280, 720, 1.0f));

    Rml::Element* probe = Document(controller)->AppendChild(Document(controller)->CreateElement("div"));
    probe->SetInnerRML("<div id='fp-body'>a</div><div id='fp-mono' class='mono'>1</div>"
                       "<div class='match-header'><div id='fp-header' class='match-score'>b</div></div>"
                       "<div id='fp-title' class='card-title'>c</div>");
    auto family = [&](const char* id) {
        RmlContext(controller)->Update();
        Rml::Element* element = Document(controller)->GetElementById(id);
        return element ? Rml::StringUtilities::ToLower(element->GetComputedValues().font_family()) : std::string("<missing>");
    };
    auto apply = [&](std::string ui, std::string mono, std::string display) {
        Config::Update([&](ConfigData& c) {
            c.font_ui = ui;
            c.font_mono = mono;
            c.font_display = display;
        },
                       true);
        controller.Update(Config::Read());
    };

    EXPECT_EQ(family("fp-body"), "inter");
    EXPECT_EQ(family("fp-mono"), "jetbrains mono");
    EXPECT_EQ(family("fp-header"), "inter");
    EXPECT_EQ(family("fp-title"), "russo one");

    apply("", "Russo One", "");
    EXPECT_EQ(family("fp-body"), "inter");
    EXPECT_EQ(family("fp-mono"), "russo one");
    EXPECT_EQ(family("fp-header"), "inter");
    EXPECT_EQ(family("fp-title"), "russo one");

    apply("Arial", "", "JetBrains Mono");
    EXPECT_EQ(family("fp-body"), "omnistats-system arial");
    EXPECT_EQ(family("fp-mono"), "jetbrains mono");
    EXPECT_EQ(family("fp-header"), "omnistats-system arial");
    EXPECT_EQ(family("fp-title"), "jetbrains mono");
    OpenNote(controller, "Steam|font-note", "Font Note");
    controller.Render();
    RmlContext(controller)->Update();
    ASSERT_NE(NoteDocument(controller), nullptr);
    Rml::Element* noteName = NoteDocument(controller)->QuerySelector(".player-note-name");
    ASSERT_NE(noteName, nullptr);
    EXPECT_EQ(Rml::StringUtilities::ToLower(NoteDocument(controller)->GetComputedValues().font_family()), "omnistats-system arial");
    EXPECT_EQ(Rml::StringUtilities::ToLower(noteName->GetComputedValues().font_family()), "jetbrains mono");

    apply("No Such Font OmniStats", "", "");
    EXPECT_EQ(family("fp-body"), "inter");

    DestroyWindow(hwnd);
}

TEST_F(RmlUiControllerStateTest, SettingsWindowStaysInsideClientAreaAfterResize) {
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

    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(hwnd, device.Get(), context.Get(), 1920, 1080, 1.0f));
    controller.Update(Config::Read());
    controller.Render();

    controller.Resize(1223, 1032, 1.0f);
    controller.Update(Config::Read());
    controller.Render();

    auto* window = SettingsRoot(controller)->QuerySelector(".settings-window");
    ASSERT_NE(window, nullptr);
    EXPECT_GE(window->GetAbsoluteOffset().x, 0.0f);
    EXPECT_LE(window->GetAbsoluteOffset().x + window->GetOffsetWidth(), 1223.0f);
    EXPECT_LE(window->GetAbsoluteOffset().y + window->GetOffsetHeight(), 1032.0f);

    DestroyWindow(hwnd);
}

TEST_F(RmlUiControllerStateTest, DraggingQuickSetupToAnEdgeKeepsDoneReachableAfterNavigationAndResize) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 800));
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), true);
    controller.Render();
    auto* root = SettingsRoot(controller);
    auto* header = root->QuerySelector(".settings-header");
    ASSERT_NE(header, nullptr);
    const auto point = header->GetAbsoluteOffset() + Rml::Vector2f(40, 12);
    controller.ProcessWindowMessage(nullptr, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(static_cast<int>(point.x), static_cast<int>(point.y)));
    controller.ProcessWindowMessage(nullptr, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(1260, 795));
    controller.ProcessWindowMessage(nullptr, WM_LBUTTONUP, 0, MAKELPARAM(1260, 795));
    controller.Render();
    auto* window = root->QuerySelector(".settings-window");
    ASSERT_NE(window, nullptr);
    EXPECT_NEAR(window->GetAbsoluteTop() + window->GetOffsetHeight(), 800, 1.0f);
    auto* behavior = root->QuerySelector("[data-action='settings-more']");
    ASSERT_NE(behavior, nullptr);
    Click(controller, behavior);
    const auto check = [&](int width, int height) {
        controller.Update(Config::Read(), true);
        controller.Render();
        auto* done = root->QuerySelector("[data-action='close-settings']");
        ASSERT_NE(done, nullptr);
        const auto pos = done->GetAbsoluteOffset();
        EXPECT_LE(pos.x + done->GetOffsetWidth(), width + 1);
        EXPECT_LE(pos.y + done->GetOffsetHeight(), height + 1);
        EXPECT_TRUE(done->IsVisible());
        EXPECT_EQ(RmlContext(controller)->GetElementAtPoint(pos + done->GetBox().GetSize() * 0.5f), done);
    };
    check(1280, 800);
    controller.Resize(800, 600, 1.25f);
    check(800, 600);
}

TEST_F(RmlUiControllerStateTest, LongSettingsPagesScrollAndPreservePositionAfterChanges) {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL featureLevel;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                   D3D11_SDK_VERSION, &device, &featureLevel, &context);
    if (FAILED(hr)) {
        GTEST_SKIP() << "WARP device creation not available in this environment.";
    }

    HWND hwnd = CreateWindowExA(0, "STATIC", "test", WS_POPUP, 0, 0, 1920, 1080, nullptr, nullptr, GetModuleHandle(nullptr), nullptr);
    ASSERT_TRUE(hwnd != nullptr);

    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(hwnd, device.Get(), context.Get(), 1920, 1080, 1.0f));

    // The footer must remain reachable on every page, including Cards.
    state->ui.showMenu = true;
    controller.Update(Config::Read());
    controller.Render();

    for (int page = 0; page < SettingsPageCount; ++page) {
        SetSettingsPage(controller, page);
        controller.Update(Config::Read());
        controller.Render();
        auto* root = SettingsRoot(controller);
        ASSERT_NE(root, nullptr);
        auto* body = root->QuerySelector(".settings-page");
        auto* footer = root->QuerySelector(".settings-footer");
        ASSERT_NE(body, nullptr);
        ASSERT_NE(footer, nullptr);
        EXPECT_GT(body->GetClientHeight(), 0.0f);
        EXPECT_LE(footer->GetAbsoluteOffset().y + footer->GetOffsetHeight(), 1080.0f);
        if (page == 6) {
            auto* edit = body->QuerySelector("[data-action='toggle-card-details']");
            ASSERT_NE(edit, nullptr);
            Click(controller, edit);
            controller.Render();
            body = root->QuerySelector(".settings-page");
            ASSERT_GT(body->GetScrollHeight(), body->GetClientHeight());
            body->SetScrollTop(220.0f);
            const float offset = body->GetScrollTop();
            ASSERT_GT(offset, 0.0f);
            RefreshSettings(controller);
            body = SettingsRoot(controller)->QuerySelector(".settings-page");
            ASSERT_NE(body, nullptr);
            EXPECT_FLOAT_EQ(body->GetScrollTop(), offset);
        }
        if (page == 9) {
            auto* uploads = root->QuerySelector("[data-action='settings-group:uploads']");
            ASSERT_NE(uploads, nullptr);
            Click(controller, uploads);
            controller.Render();
            auto* token = root->QuerySelector("[data-setting='ballchasing_token']");
            ASSERT_NE(token, nullptr);
            ASSERT_TRUE(token->Focus());
            const std::string value = "qa-token-with-many-characters";
            for (char ch : value) {
                controller.ProcessWindowMessage(hwnd, WM_CHAR, static_cast<WPARAM>(ch), 0);
                LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState&) {});
                // Mirror Overlay::RunLoop: the render loop reports the config
                // revision it observed, so a local edit is not mistaken for an
                // external change that would rebuild the focused Settings DOM.
                controller.Update(Config::Read(), true, Config::Revision());
                controller.Render();
            }
            EXPECT_EQ(Config::Read().ballchasing_token, value);
            EXPECT_EQ(SettingsRoot(controller)->QuerySelector("[data-setting='ballchasing_token']"), token);
        }
    }

    // 3. Close settings (like pressing F5 or Escape again)
    state->ui.showMenu = false;
    controller.Update(Config::Read());
    controller.Render();

    DestroyWindow(hwnd);
}

TEST_F(RmlUiControllerStateTest, SettingsRefreshPreservesSelectOptionsAndUpdatesSelection) {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL featureLevel;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                   D3D11_SDK_VERSION, &device, &featureLevel, &context);
    if (FAILED(hr)) {
        GTEST_SKIP() << "WARP device creation not available in this environment.";
    }

    HWND hwnd = CreateWindowExA(0, "STATIC", "test", WS_POPUP, 0, 0, 1920, 1080, nullptr, nullptr, GetModuleHandle(nullptr), nullptr);
    ASSERT_TRUE(hwnd != nullptr);
    Config::Update([](ConfigData& c) { c.season_reminder_days = 3; }, true);

    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(hwnd, device.Get(), context.Get(), 1920, 1080, 1.0f));
    state->ui.showMenu = true;
    controller.Update(Config::Read());
    controller.Render();

    SetSettingsPage(controller, 1);
    controller.Update(Config::Read(), true);
    auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(
        SettingsRoot(controller)->QuerySelector("[data-setting='season_reminder_days']"));
    ASSERT_NE(select, nullptr);
    ASSERT_EQ(select->GetNumOptions(), 4);
    EXPECT_EQ(select->GetValue(), "3");

    const std::vector<int> selections = {7, 14, 0, 3, 7};
    const std::vector<std::string> optionValues = {"0", "3", "7", "14"};
    for (int days : selections) {
        Config::Update([days](ConfigData& c) { c.season_reminder_days = days; }, true);
        controller.Update(Config::Read(), true, Config::Revision());
        RefreshSettings(controller);
        RefreshSettings(controller);
        auto* current = dynamic_cast<Rml::ElementFormControlSelect*>(
            SettingsRoot(controller)->QuerySelector("[data-setting='season_reminder_days']"));
        ASSERT_EQ(current, select);
        ASSERT_EQ(current->GetNumOptions(), static_cast<int>(optionValues.size()));
        EXPECT_EQ(current->GetValue(), std::to_string(days));
        for (int i = 0; i < current->GetNumOptions(); ++i) {
            ASSERT_NE(current->GetOption(i), nullptr);
            EXPECT_EQ(current->GetOption(i)->GetAttribute<Rml::String>("value", ""), optionValues[i]);
        }
    }
    DestroyWindow(hwnd);
}

TEST_F(RmlUiControllerStateTest, SettingsDisclosureRetainsFontOptionsAndPageLabels) {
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
    Config::Update([](ConfigData& c) { c.font_ui.clear(); c.ui_scale = 1.0f; }, true);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(hwnd, device.Get(), context.Get(), 1920, 1080, 1.0f));
    controller.Update(Config::Read());
    controller.Render();

    const auto click = [&](Rml::Element* element) {
        const auto center = element->GetAbsoluteOffset() +
                            Rml::Vector2f(element->GetOffsetWidth() * 0.5f, element->GetOffsetHeight() * 0.5f);
        const LPARAM position = MAKELPARAM(static_cast<int>(center.x), static_cast<int>(center.y));
        controller.ProcessWindowMessage(hwnd, WM_MOUSEMOVE, 0, position);
        controller.ProcessWindowMessage(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, position);
        controller.ProcessWindowMessage(hwnd, WM_LBUTTONUP, 0, position);
        controller.Render();
    };
    auto* appearance = SettingsRoot(controller)->QuerySelector("[data-action='settings-page'][data-page='2']");
    ASSERT_NE(appearance, nullptr);
    click(appearance);

    auto* disclosure = SettingsRoot(controller)->QuerySelector("[data-action='toggle-advanced-appearance']");
    ASSERT_NE(disclosure, nullptr);
    disclosure->ScrollIntoView(false);
    controller.Render();
    click(disclosure);
    controller.Update(Config::Read(), false);
    controller.Update(Config::Read(), false);
    controller.Render();
    auto* page = SettingsRoot(controller)->QuerySelector(".settings-page");
    auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(
        page->QuerySelector("[data-setting='font_ui']"));
    ASSERT_NE(select, nullptr);
    ASSERT_GE(select->GetNumOptions(), 4);
    EXPECT_EQ(select->GetOption(0)->GetInnerRML(), "Default");
    EXPECT_EQ(select->GetOption(1)->GetAttribute<Rml::String>("value", ""), "Inter");
    EXPECT_FALSE(select->GetOption(1)->GetInnerRML().empty());
    EXPECT_EQ(select->GetValue(), "");

    select->ScrollIntoView(false);
    controller.Render();
    click(select);
    ASSERT_TRUE(select->IsSelectBoxVisible());
    auto* inter = select->GetOption(1);
    ASSERT_NE(inter, nullptr);
    click(inter);
    EXPECT_EQ(Config::Read().font_ui, "Inter");
    controller.Update(Config::Read(), false);
    controller.Update(Config::Read(), false);
    controller.Render();
    select = dynamic_cast<Rml::ElementFormControlSelect*>(
        SettingsRoot(controller)->QuerySelector("[data-setting='font_ui']"));
    ASSERT_NE(select, nullptr);
    EXPECT_EQ(select->GetValue(), "Inter");
    EXPECT_FALSE(select->GetOption(1)->GetInnerRML().empty());

    DestroyWindow(hwnd);
}

TEST_F(RmlUiControllerStateTest, SettingsDataShowsDetailedStatsRecordedSummary) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    state->ui.showMenu = true;
    ASSERT_TRUE(db->Initialize(":memory:"));
    RmlUiController controller(state, db);

    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    SelectDataSettings(controller);
    const auto config = Config::Read();
    controller.Update(config, false);
    ASSERT_NE(SettingsRoot(controller), nullptr);
    EXPECT_NE(SettingsRoot(controller)->GetInnerRML().find("Detailed stats not yet recorded"), std::string::npos);

    MatchSaveSnapshot snap;
    snap.arenaName = "DFH Stadium";
    snap.matchGuid = "settings-data-guid";
    snap.playlistId = 11;
    snap.myTeam = 0;
    snap.winnerTeam = 0;
    snap.validResult = true;
    snap.score[0] = 3;
    snap.score[1] = 1;
    snap.myPrimaryId = "Steam|settings-data";
    snap.endedAtUnixMs = 1'791'936'000'000; // 2026-10-14 00:00:00 UTC
    snap.roster["Steam|settings-data"] =
        PlayerData{.primaryId = "Steam|settings-data", .name = "Player", .team = 0, .mmr = 1200, .goals = 2};
    db->AsyncSaveMatch(snap);
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto summary = db->DetailedStatsSummaryModel().Read();
        return summary.state == database::ReadState::Ready && summary.value && summary.value->matchCount == 1;
    }));
    controller.Update(config, false);
    const std::string rendered = SettingsRoot(controller)->GetInnerRML();
    EXPECT_NE(rendered.find("Detailed stats recorded since 2026-10-14 · 1 match"), std::string::npos) << rendered;
}

TEST_F(RmlUiControllerStateTest, DisplaySettingsPersistsReplayVisibilityWithoutEditMode) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";

    Config::Update([](ConfigData& c) {
        c.overlay_layout = OverlayLayout::DefaultOverlayLayout();
        c.show_lobby_ranks_overlay = true;
    },
                   false);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;

    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    SetSettingsPage(controller, 6);
    controller.Update(Config::Read(), true);
    auto* details = SettingsRoot(controller)->QuerySelector("[data-action='toggle-card-details']");
    ASSERT_NE(details, nullptr);
    Click(controller, details);
    controller.Update(Config::Read(), false);
    controller.Render();

    auto* root = SettingsRoot(controller);
    ASSERT_NE(root, nullptr);

    auto* hideReplayCheckbox = root->QuerySelector("[data-setting='widget_vis_hide_replay:lobby-ranks']");
    ASSERT_NE(hideReplayCheckbox, nullptr);

    hideReplayCheckbox->Click();
    controller.Update(Config::Read(), true, Config::Revision());
    controller.Render();

    const ConfigData updated = Config::Read();
    const auto vis = OverlayLayout::GetWidgetVisibility(updated.overlay_layout, DashboardLayout::WidgetId::LobbyRanks);
    EXPECT_TRUE(vis.hideDuringReplay);
    EXPECT_FALSE(state->ui.dashboardLayoutEditMode);
}

TEST_F(RmlUiControllerStateTest, CardTextSizeScalesOnlyTheSelectedCardAcrossDisplayModes) {
    using Id = DashboardLayout::WidgetId;
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";

    Config::Update([](ConfigData& c) {
        c.ui_scale = 1.0f;
        c.card_text_percent.fill(100);
        c.show_lobby_ranks_overlay = true;
        c.LobbyRankColumn(MmrCategory::TwoVTwo) = true;
        c.LobbyRankColumn(MmrCategory::Tourny) = true;
        c.show_session_record = true;
        OverlayLayout::ContainerConfig stack;
        stack.id = "text-size-stack";
        stack.x = 670.0f;
        stack.y = 24.0f;
        stack.widgets = {Id::LobbyRanks, Id::SessionStats};
        stack.visibility.mode = OverlayLayout::Visibility::Always;
        c.overlay_layout.containers = {stack};
        c.overlay_layout.disabledWidgets.clear();
        c.dashboard_layout.widgets = {
            {Id::LobbyRanks, DashboardLayout::Zone::Top, 0},
            {Id::SessionStats, DashboardLayout::Zone::Top, 1}};
    },
                   true);

    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    state->SetOverlayVisible(true);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.inMatch = true;
        PlayerData player;
        player.primaryId = "Steam|76561198000000001|0";
        player.name = "Tournament player";
        player.playlists = {{"2v2", 1250}, {"t", 1010}};
        player.playlistTiers = {{"2v2", "Champion II Div II"}, {"t", "Diamond II Div III"}};
        player.fetched = true;
        match.roster.emplace(player.primaryId, std::move(player));
    });
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    controller.Update(Config::Read());
    controller.Render();

    const auto lobbyText = [](Rml::Element* root) { return root->QuerySelector(".lobby-rank-cell"); };
    const auto sessionText = [](Rml::Element* root) {
        return root->QuerySelector("[data-live-widget='session'] .metric-label");
    };
    auto* overlay = OverlayRoot(controller);
    ASSERT_NE(lobbyText(overlay), nullptr);
    ASSERT_NE(sessionText(overlay), nullptr);
    const float lobbyFont = lobbyText(overlay)->GetComputedValues().font_size();
    const float lobbyColumn = lobbyText(overlay)->GetOffsetWidth();
    const float sessionFont = sessionText(overlay)->GetComputedValues().font_size();

    const auto capture = [&](const char* name) {
        if (const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR"); dir && *dir) {
            std::filesystem::create_directories(dir);
            const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            warp.context->ClearRenderTargetView(warp.target.Get(), clear);
            controller.Render();
            std::string error;
            EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, 1280, 900, 0.0f,
                                                                (std::filesystem::path(dir) / name).wstring(), error))
                << error;
        }
    };
    SetSettingsPage(controller, 6);
    controller.Update(Config::Read(), true);
    auto* details = SettingsRoot(controller)->QuerySelector("[data-action='toggle-card-details']");
    ASSERT_NE(details, nullptr);
    details->DispatchEvent("click", {});
    if (std::getenv("OMNISTATS_CAPTURE_DIR")) {
        auto* page = SettingsRoot(controller)->QuerySelector(".settings-page");
        details = page->QuerySelector("[data-action='toggle-card-details']");
        details->ScrollIntoView(true);
        page->SetScrollTop(std::max(0.0f, page->GetScrollTop() - 80.0f));
    }
    capture("card-options-display.png");

    auto* appearance = SettingsRoot(controller)->QuerySelector("[data-action='settings-page'][data-page='2']");
    ASSERT_NE(appearance, nullptr);
    appearance->DispatchEvent("click", {});
    const auto select = [&](const char* selector) {
        return dynamic_cast<Rml::ElementFormControl*>(SettingsRoot(controller)->QuerySelector(selector));
    };
    auto* card = select("[data-setting='card_text_widget']");
    ASSERT_NE(card, nullptr);
    card->SetValue("lobby-ranks");
    controller.Update(Config::Read(), false);
    auto* scale = select("[data-setting='widget_text_percent']");
    ASSERT_NE(scale, nullptr);
    scale->SetValue("150");
    controller.Update(Config::Read(), true, Config::Revision());
    controller.Render();

    ASSERT_NE(lobbyText(overlay), nullptr);
    ASSERT_NE(sessionText(overlay), nullptr);
    EXPECT_NEAR(lobbyText(overlay)->GetComputedValues().font_size(), lobbyFont * 1.5f, 0.01f);
    EXPECT_GT(lobbyText(overlay)->GetOffsetWidth(), lobbyColumn);
    EXPECT_FLOAT_EQ(sessionText(overlay)->GetComputedValues().font_size(), sessionFont);

    capture("card-text-size-appearance.png");
    card = select("[data-setting='card_text_widget']");
    ASSERT_NE(card, nullptr);
    card->SetValue("session");
    controller.Update(Config::Read(), false);
    scale = select("[data-setting='widget_text_percent']");
    ASSERT_NE(scale, nullptr);
    EXPECT_EQ(scale->GetValue(), "100");

    Config::Save();
    Config::Load();
    auto dashboard = Config::Read();
    dashboard.second_monitor_mode = true;
    state->ui.showMenu = false;
    controller.Update(dashboard);
    controller.Render();
    ASSERT_NE(lobbyText(DashboardRoot(controller)), nullptr);
    EXPECT_NEAR(lobbyText(DashboardRoot(controller))->GetComputedValues().font_size(), lobbyFont * 1.5f, 0.01f);

    dashboard.card_text_percent.fill(100);
    controller.Update(dashboard, true);
    controller.Render();
    ASSERT_NE(lobbyText(DashboardRoot(controller)), nullptr);
    EXPECT_NEAR(lobbyText(DashboardRoot(controller))->GetComputedValues().font_size(), lobbyFont, 0.01f);
    dashboard.card_text_percent[static_cast<size_t>(Id::LobbyRanks)] = 85;
    controller.Update(dashboard, true);
    controller.Render();
    ASSERT_NE(lobbyText(DashboardRoot(controller)), nullptr);
    EXPECT_NEAR(lobbyText(DashboardRoot(controller))->GetComputedValues().font_size(), lobbyFont * 0.85f, 0.01f);
}

TEST_F(RmlUiControllerStateTest, QuickSetupFollowsActualOverlayBindingsAndDisplay) {
    ConfigData config;
    config.second_monitor_mode = false;
    config.key_overlay = VK_F4;
    config.gamepad_overlay_raw = true;
    config.gamepad_overlay_raw_button = 13;
    EXPECT_NE(SettingsPages::RenderGeneral(config, 1920, 1080, 1.0f, false).find("F4 or Raw Button 13"), std::string::npos);
    config.key_overlay = 0;
    EXPECT_NE(SettingsPages::RenderGeneral(config, 1920, 1080, 1.0f, false).find("Raw Button 13"), std::string::npos);
    config.gamepad_overlay_raw_button = -1;
    EXPECT_NE(SettingsPages::RenderGeneral(config, 1920, 1080, 1.0f, false).find("Controls"), std::string::npos);
    config.second_monitor_mode = true;
    config.key_overlay = VK_F4;
    EXPECT_EQ(SettingsPages::RenderGeneral(config, 1920, 1080, 1.0f, false).find("F4"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, QuickSetupOpensPositioningWithoutTogglingAnActiveEditorOff) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 800));
    for (bool dashboard : {false, true}) {
        Config::Update([&](ConfigData& c) { c.second_monitor_mode = dashboard; }, false);
        auto state = std::make_shared<UiState>();
        RmlUiController controller(state, nullptr);
        ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
        for (bool editing : {false, true}) {
            state->ui.showMenu = true;
            state->ui.dashboardLayoutEditMode = editing;
            controller.Update(Config::Read(), true);
            controller.Render();
            auto* position = SettingsRoot(controller)->QuerySelector(".layout-caption button");
            ASSERT_NE(position, nullptr);
            Click(controller, position);
            controller.Render();
            EXPECT_TRUE(state->ui.dashboardLayoutEditMode);
            EXPECT_FALSE(state->ui.showMenu);
        }
    }
}

TEST_F(RmlUiControllerStateTest, SettingsRailStaysPutAndKeyboardFindRevealsTheMatchedRow) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 900));
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    controller.Update(Config::Read(), true);
    controller.Render();
    auto* root = SettingsRoot(controller);
    auto* context = RmlContext(controller);
    auto* appearance = root->QuerySelector(".settings-nav [data-page='2']");
    ASSERT_NE(appearance, nullptr);
    const auto pos = appearance->GetAbsoluteOffset() + appearance->GetBox().GetSize() * 0.5f;
    const auto revision = Config::Revision();
    for (const auto* selector : {".settings-nav [data-page='2']", "[data-action='settings-more']", ".settings-page [data-page='12']", ".settings-nav [data-page='3']"}) {
        auto* link = root->QuerySelector(selector);
        ASSERT_NE(link, nullptr) << selector;
        Click(controller, link);
        controller.Render();
        EXPECT_EQ(context->GetElementAtPoint(pos), root->QuerySelector(".settings-nav [data-page='2']"));
    }
    const auto find = [&](std::string_view text) {
        BYTE original[256], keys[256]{};
        ASSERT_TRUE(GetKeyboardState(original));
        keys[VK_CONTROL] = 0x80;
        ASSERT_TRUE(SetKeyboardState(keys));
        controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, 'F', 0);
        ASSERT_TRUE(SetKeyboardState(original));
        ASSERT_EQ(context->GetFocusElement(), root->QuerySelector(".settings-search"));
        for (auto ch : text)
            controller.ProcessWindowMessage(nullptr, WM_CHAR, ch, 0);
        controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_RETURN, 0);
        controller.Update(Config::Read(), false);
        controller.Render();
    };
    find("font");
    EXPECT_NE(root->QuerySelector(".settings-page[data-page='3']"), nullptr);
    EXPECT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_ESCAPE, 0));
    EXPECT_TRUE(state->ui.showMenu);
    EXPECT_EQ(root->QuerySelector("[data-action='settings-search-clear']"), nullptr);
    find("font");
    ASSERT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_DOWN, 0));
    EXPECT_NE(root->QuerySelector(".settings-nav button.active[data-page='2']"), nullptr);
    ASSERT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_UP, 0));
    EXPECT_NE(root->QuerySelector(".settings-nav button.active[data-page='12']"), nullptr);
    ASSERT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_RETURN, 0));
    controller.Update(Config::Read(), false);
    controller.Render();
    EXPECT_NE(root->QuerySelector("[data-setting='streaming_font']"), nullptr);
    EXPECT_EQ(root->QuerySelector("[data-action='settings-search-clear']"), nullptr);
    find("Demolition Tracker");
    auto* timing = root->QuerySelector("[data-setting='widget_vis_mode:demos']");
    ASSERT_NE(timing, nullptr);
    EXPECT_EQ(context->GetFocusElement(), timing);
    EXPECT_LE(timing->GetAbsoluteTop() + timing->GetOffsetHeight(), root->QuerySelector(".settings-footer")->GetAbsoluteTop());
    for (const auto& [term, setting] : std::initializer_list<std::pair<const char*, const char*>>{
             {"obs font", "streaming_font"}, {"obs opacity", "streaming_opacity"}, {"appearance fonts", "font_ui"}, {"auto updates", "enable_auto_updates"}}) {
        SCOPED_TRACE(term);
        find(term);
        auto* field = root->QuerySelector(std::string("[data-setting='") + setting + "']");
        ASSERT_NE(field, nullptr);
        auto* body = root->QuerySelector(".settings-page");
        EXPECT_GE(field->GetAbsoluteTop(), body->GetAbsoluteTop() - 1);
        EXPECT_LE(field->GetAbsoluteTop() + field->GetOffsetHeight(), body->GetAbsoluteTop() + body->GetClientHeight() + 1);
    }
    EXPECT_EQ(Config::Revision(), revision);
}

TEST_F(RmlUiControllerStateTest, SettingsSearchNavigatesToRanksAndKeepsOtherSectionsReachable) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 900));
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    controller.Update(Config::Read(), true);
    controller.Render();
    auto* root = SettingsRoot(controller);
    EXPECT_EQ(root->QuerySelector(".settings-nav [data-page='9']"), nullptr);
    EXPECT_NE(root->QuerySelector("[data-action='settings-page'][data-page='10']"), nullptr);
    auto* search = dynamic_cast<Rml::ElementFormControl*>(root->QuerySelector("[data-setting='settings_search']"));
    ASSERT_NE(search, nullptr);
    const auto center = search->GetAbsoluteOffset() + Rml::Vector2f(search->GetOffsetWidth() * .5f, search->GetOffsetHeight() * .5f);
    const LPARAM pos = MAKELPARAM(static_cast<int>(center.x), static_cast<int>(center.y));
    controller.ProcessWindowMessage(nullptr, WM_LBUTTONDOWN, MK_LBUTTON, pos);
    controller.ProcessWindowMessage(nullptr, WM_LBUTTONUP, 0, pos);
    ASSERT_EQ(RmlContext(controller)->GetFocusElement(), search);
    std::string expected;
    for (char ch : std::string("lifetimex")) {
        expected += ch;
        controller.ProcessWindowMessage(nullptr, WM_CHAR, static_cast<WPARAM>(ch), 0);
        EXPECT_EQ(search->GetValue(), expected);
        EXPECT_FALSE(HasDeferredSelectRebuild(controller));
        controller.Update(Config::Read(), false);
        controller.Render();
        ASSERT_EQ(RmlContext(controller)->GetFocusElement(), search);
        EXPECT_EQ(search->GetValue(), expected);
    }
    controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_BACK, 0);
    controller.ProcessWindowMessage(nullptr, WM_KEYUP, VK_BACK, 0);
    controller.Update(Config::Read(), false);
    controller.Render();
    EXPECT_EQ(search->GetValue(), "lifetime");
    ASSERT_EQ(RmlContext(controller)->GetFocusElement(), search);
    root = SettingsRoot(controller);
    auto* ranks = root->QuerySelector(".settings-nav [data-action='settings-page'][data-page='8']");
    ASSERT_NE(ranks, nullptr);
    EXPECT_NE(root->QuerySelector(".settings-nav [data-shortcut]"), nullptr);
    EXPECT_EQ(root->QuerySelector("[data-setting='settings_search']"), search);
    Click(controller, ranks);
    controller.Update(Config::Read(), true);
    EXPECT_NE(root->QuerySelector("[data-setting='graph_default_lifetime']"), nullptr);
    auto* more = root->QuerySelector("[data-action='settings-more']");
    ASSERT_NE(more, nullptr);
    Click(controller, more);
    controller.Update(Config::Read(), false);
    EXPECT_NE(root->QuerySelector(".settings-page [data-action='settings-page'][data-page='9']"), nullptr);
    EXPECT_NE(root->QuerySelector(".settings-page [data-action='settings-page'][data-page='12']"), nullptr);
    EXPECT_EQ(root->QuerySelector("[data-setting='ballchasing_token']"), nullptr);
    if (const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR"); dir && *dir) {
        std::filesystem::create_directories(dir);
        const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        warp.context->ClearRenderTargetView(warp.target.Get(), clear);
        controller.Render();
        auto* window = root->QuerySelector(".settings-window");
        ASSERT_NE(window, nullptr);
        std::string error;
        const int x = static_cast<int>(window->GetAbsoluteLeft());
        const int y = static_cast<int>(window->GetAbsoluteTop());
        EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), x, y,
                                                            static_cast<int>(window->GetOffsetWidth()), static_cast<int>(window->GetOffsetHeight()), 0.0f,
                                                            (std::filesystem::path(dir) / "settings-ranks.png").wstring(), error))
            << error;
    }
}
TEST_F(RmlUiControllerStateTest, SearchOpensCollapsedStatisticsAtMatchingTabWithoutChangingPreferences) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 800));
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), true);
    controller.Render();
    auto* root = SettingsRoot(controller);
    const auto revision = Config::Revision();
    ASSERT_EQ(root->QuerySelector(".settings-nav [data-page='7']"), nullptr);
    for (const auto& [query, setting] : std::vector<std::pair<std::string, std::string>>{
             {"previous games", "previous_games_limit"}, {"rank icons", "use_rank_icons"}, {"player streaks", "show_player_streaks"}, {"session goals", "show_session_goals"}}) {
        auto* search = root->QuerySelector("[data-setting='settings_search']");
        ASSERT_NE(search, nullptr);
        ASSERT_TRUE(search->Focus());
        for (char ch : query)
            controller.ProcessWindowMessage(nullptr, WM_CHAR, static_cast<WPARAM>(ch), 0);
        controller.Update(Config::Read(), false);
        controller.Render();
        auto* result = root->QuerySelector(".settings-nav [data-page='7']");
        ASSERT_NE(result, nullptr) << query;
        Click(controller, result);
        controller.Update(Config::Read(), false);
        controller.Render();
        EXPECT_NE(root->QuerySelector("[data-setting='" + setting + "']"), nullptr) << query;
        EXPECT_NE(root->QuerySelector(".settings-nav button.active[data-action='settings-more']"), nullptr);
        EXPECT_NE(root->QuerySelector(".settings-page[data-page='7']"), nullptr);
    }
    auto* details = root->QuerySelector("[data-action='stats-group'][data-group='2']");
    ASSERT_NE(details, nullptr);
    Click(controller, details);
    EXPECT_NE(root->QuerySelector("[data-setting='previous_games_limit']"), nullptr);
    EXPECT_EQ(root->QuerySelector("[data-setting='show_session_goals']"), nullptr);
    EXPECT_EQ(Config::Revision(), revision);
}

TEST_F(RmlUiControllerStateTest, FindHiddenSettingsWithoutOptingInOrLeavingTheUploadTokenVisible) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 800));
    Config::Update([](ConfigData& c) {
        c.auto_upload_replays = false;
        c.streaming_enabled = false;
        c.optin_summaries = false;
        c.ballchasing_token = "saved-token";
        c.key_menu = VK_F8;
    },
                   false);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), true);
    controller.Render();
    auto* root = SettingsRoot(controller);
    const auto revision = Config::Revision();
    const auto open = [&](std::string_view term, int page, const char* selector) {
        SCOPED_TRACE(term);
        auto* search = root->QuerySelector("[data-setting='settings_search']");
        ASSERT_NE(search, nullptr);
        ASSERT_TRUE(search->Focus());
        for (char ch : term)
            controller.ProcessWindowMessage(nullptr, WM_CHAR, ch, 0);
        controller.Update(Config::Read(), false);
        controller.Render();
        auto* result = root->QuerySelector(".settings-nav [data-page='" + std::to_string(page) + "']");
        ASSERT_NE(result, nullptr);
        Click(controller, result);
        controller.Update(Config::Read(), false);
        controller.Render();
        auto* control = root->QuerySelector(selector);
        ASSERT_NE(control, nullptr);
        EXPECT_TRUE(control->IsVisible());
    };
    open("startup", 13, "[data-setting='run_on_startup']");
    open("F8", 3, "[data-action='capture-bind']");
    open("share match summaries", 5, "[data-setting='optin_summaries']");
    open("hide player names", 12, "[data-setting='streaming_hide_names']");
    open("obs port", 12, "[data-setting='streaming_port']");
    open("obs font", 12, "[data-setting='streaming_font']");
    open("auto-save", 9, "[data-setting='auto_save_replays']");
    EXPECT_EQ(root->QuerySelector("[data-setting='ballchasing_token']"), nullptr);
    open("ballchasing token", 9, "input[type='password'][data-setting='ballchasing_token']");
    auto* show = root->QuerySelector("[data-action='toggle-token']");
    ASSERT_NE(show, nullptr);
    Click(controller, show);
    EXPECT_NE(root->QuerySelector("input[type='text'][data-setting='ballchasing_token']"), nullptr);
    for (int i = 0; i < 2; ++i) {
        auto* fold = root->QuerySelector("[data-action='settings-group:uploads']");
        ASSERT_NE(fold, nullptr);
        Click(controller, fold);
        if (i == 0) EXPECT_EQ(root->GetInnerRML().find("saved-token"), std::string::npos);
    }
    EXPECT_NE(root->QuerySelector("input[type='password'][data-setting='ballchasing_token']"), nullptr);
    EXPECT_EQ(Config::Revision(), revision);
}

TEST_F(RmlUiControllerStateTest, PageResetPreservesIdentityAndOtherPreferences) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 900));
    Config::Update([](ConfigData& c) {
        c.last_primary_id = "Steam|reset-test";
        c.ballchasing_token = "test-token";
        c.imperial_units = true;
        c.crossbar_display_mode = "speed";
        c.use_roman_numerals = false;
        c.previous_games_limit = 50;
    },
                   false);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    SetSettingsPage(controller, 11);
    controller.Update(Config::Read(), true);
    auto* reset = SettingsRoot(controller)->QuerySelector("[data-action='settings-reset-page']");
    ASSERT_NE(reset, nullptr);
    Click(controller, reset);
    const ConfigData saved = Config::Read();
    EXPECT_EQ(saved.imperial_units, ConfigData{}.imperial_units);
    EXPECT_EQ(saved.crossbar_display_mode, ConfigData{}.crossbar_display_mode);
    EXPECT_EQ(saved.use_roman_numerals, ConfigData{}.use_roman_numerals);
    EXPECT_EQ(saved.last_primary_id, "Steam|reset-test");
    EXPECT_EQ(saved.ballchasing_token, "test-token");
    EXPECT_EQ(saved.previous_games_limit, 50);
}

TEST_F(RmlUiControllerStateTest, FixedHeightButtonsHaveCenteredLineBoxes) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 900));
    Config::Update([](ConfigData& c) { c.ui_scale = 1.0f; }, false);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    controller.Update(Config::Read(), true);
    controller.Render();

    auto* root = SettingsRoot(controller);
    ASSERT_NE(root, nullptr);
    auto check = [](Rml::Element* button) {
        ASSERT_NE(button, nullptr);
        const auto& box = button->GetBox();
        const auto contentHeight = box.GetSize(Rml::BoxArea::Content).y;
        EXPECT_NEAR(contentHeight, button->GetComputedValues().line_height().value, 1.0f)
            << button->GetInnerRML();
        EXPECT_NEAR(box.GetPosition(Rml::BoxArea::Content).y,
                    box.GetSize(Rml::BoxArea::Border).y - contentHeight -
                        box.GetPosition(Rml::BoxArea::Content).y,
                    1.0f)
            << button->GetInnerRML();
    };
    auto* search = root->QuerySelector("[data-setting='settings_search']");
    ASSERT_NE(search, nullptr);
    ASSERT_TRUE(search->Focus());
    controller.ProcessWindowMessage(nullptr, WM_CHAR, 'c', 0);
    controller.Update(Config::Read(), false);
    controller.Render();
    auto* clear = root->QuerySelector("[data-action='settings-search-clear']");
    ASSERT_NE(clear, nullptr);
    EXPECT_NEAR(clear->GetOffsetHeight(), search->GetOffsetHeight(), 1.0f);
    check(clear);
    check(root->QuerySelector(".settings-nav button"));
    check(root->QuerySelector(".settings-footer button"));

    SetSettingsPage(controller, 6);
    controller.Update(Config::Read(), true);
    controller.Render();
    auto* details = root->QuerySelector("[data-action='toggle-card-details']");
    ASSERT_NE(details, nullptr);
    Click(controller, details);
    controller.Render();
    check(root->QuerySelector(".card-options-disclosure [data-action='overlay-edit-toggle']"));
    check(root->QuerySelector(".card-options-disclosure [data-action='toggle-card-details']"));

    // Exercise the same shared styles used by Accounts, history filters and graphs.
    auto samples = root->GetOwnerDocument()->CreateElement("div");
    samples->SetInnerRML(
        "<div class='row gap-sm'><button class='ghost'>Normal</button>"
        "<button class='ghost compact accounts-action-btn'>Refresh</button>"
        "<button class='tab-button pill'>Competitive</button>"
        "<div class='graph-zoom'><button class='ghost zoom-step'>&#8592;</button></div>"
        "<div class='session-view-head'><div class='graph-zoom'><button class='ghost zoom-step'>&#8594;</button></div></div>"
        "<div class='widget-controls'><div class='graph-zoom'><button class='ghost zoom-step'>&#8592;</button></div></div></div>");
    auto* sampleRoot = root->QuerySelector(".settings-page")->AppendChild(std::move(samples));
    RmlContext(controller)->Update();
    Rml::ElementList buttons;
    sampleRoot->QuerySelectorAll(buttons, "button");
    ASSERT_EQ(buttons.size(), 6u);
    for (auto* button : buttons)
        check(button);

    if (const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR"); dir && *dir) {
        std::filesystem::create_directories(dir);
        const float background[4] = {0, 0, 0, 1};
        warp.context->ClearRenderTargetView(warp.target.Get(), background);
        controller.Render();
        auto* row = root->QuerySelector(".settings-search-row");
        ASSERT_NE(row, nullptr);
        std::string error;
        EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(),
                                                            static_cast<int>(row->GetAbsoluteLeft()), static_cast<int>(row->GetAbsoluteTop()),
                                                            static_cast<int>(row->GetOffsetWidth()), static_cast<int>(row->GetOffsetHeight()), 0.0f,
                                                            (std::filesystem::path(dir) / "centered-search-button.png").wstring(), error))
            << error;
    }
}

TEST_F(RmlUiControllerStateTest, StreamingSettingsShowBrowserSourceControls) {
    WarpDevice warp;
    if (!warp.Create(1600, 1000)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    state->status->streamingServerState.store(1);
    Config::Update([](auto& c) {
        c.streaming_enabled = true;
        c.streaming_lan = false;
        c.streaming_token = std::string(64, 'a');
        c.streaming_widget = "session";
        c.streaming_color_accent = "#12AB34";
    },
                   false);
    state->status->streamingActiveOptions = {false, static_cast<uint16_t>(Config::Read().streaming_port), std::string(64, 'a')};
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1600, 1000, 1.0f));
    controller.Update(Config::Read(), true);
    controller.Render();
    auto* root = SettingsRoot(controller);
    ASSERT_NE(root, nullptr);
    auto* more = root->QuerySelector("[data-action='settings-more']");
    ASSERT_NE(more, nullptr);
    Click(controller, more);
    auto* streaming = root->QuerySelector(".settings-page [data-action='settings-page'][data-page='12']");
    ASSERT_NE(streaming, nullptr);
    Click(controller, streaming);
    controller.Update(Config::Read(), true);
    controller.Render();
    for (const auto* selector : {"[data-action='settings-group:obs-server']", "[data-action='settings-group:obs-design']"}) {
        auto* options = root->QuerySelector(selector);
        ASSERT_NE(options, nullptr);
        Click(controller, options);
        controller.Render();
    }
    for (const auto* selector : {"[data-setting='streaming_enabled']", "[data-setting='streaming_lan']",
                                 "[data-setting='streaming_widget']", "[data-setting='streaming_show_winrate']", "[data-action='streaming-copy-local']",
                                 "[data-action='streaming-preview']"}) {
        auto* element = root->QuerySelector(selector);
        ASSERT_NE(element, nullptr) << selector;
        EXPECT_FALSE(element->HasAttribute("disabled")) << selector;
    }
    auto* color = root->QuerySelector("[data-action='streaming-color:accent']");
    ASSERT_NE(color, nullptr);
    auto* reset = root->QuerySelector("[data-action='streaming-color-reset:accent']");
    ASSERT_NE(reset, nullptr);
    EXPECT_FALSE(reset->HasAttribute("disabled"));
    if (const char* directory = std::getenv("OMNISTATS_CAPTURE_DIR"); directory && *directory) {
        std::filesystem::create_directories(directory);
        const auto filename = std::filesystem::path(directory) / "streaming-settings.png";
        const float background[4] = {0, 0, 0, 1};
        warp.context->ClearRenderTargetView(warp.target.Get(), background);
        controller.Render();
        std::string error;
        EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, 1600, 1000, 0.0f, filename.wstring(), error)) << error;
        auto* page = root->QuerySelector(".settings-page");
        ASSERT_NE(page, nullptr);
        page->SetScrollTop(page->GetScrollHeight());
        RmlContext(controller)->Update();
        warp.context->ClearRenderTargetView(warp.target.Get(), background);
        controller.Render();
        EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, 1600, 1000, 0.0f,
                                                            (std::filesystem::path(directory) / "streaming-colours.png").wstring(), error))
            << error;
    }
    Click(controller, root->QuerySelector("[data-action='streaming-color-reset:accent']"));
    EXPECT_TRUE(Config::Read().streaming_color_accent.empty());
}