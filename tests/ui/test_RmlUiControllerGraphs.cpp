#include "RmlUiControllerStateFixture.hpp"
#include "core/game/RankTiers.hpp"

TEST_F(RmlUiControllerStateTest, GraphCategoryChangeRefreshesLifetimeHistoryOnce) {
    auto state = std::make_shared<SessionState>();
    int lifetimeCalls = 0;
    std::string lifetimePlaylist;
    DatabaseHooks hooks;
    hooks.onAsyncGetLifetimeMmr = [&](const std::string&, const std::string& playlist) {
        ++lifetimeCalls;
        lifetimePlaylist = playlist;
    };
    auto db = std::make_shared<DatabaseManager>(state, std::move(hooks));
    state->ui.graphMmrCategory.store(MmrCategory::TwoVTwo);
    state->history.Mutate([](auto& history) {
        history.lifetimeMmr = std::make_shared<const stores::LifetimeMmrSeries>(stores::LifetimeMmrSeries{{1}, {1200.0f}});
    });
    Config::Update([](ConfigData& c) { c.last_primary_id = "Steam|GRAPH"; }, true);
    ConfigData config = Config::Read();

    RmlUiController controller(state, db);
    controller.Update(config);
    EXPECT_EQ(lifetimeCalls, 1);

    state->ui.graphMmrCategory.store(MmrCategory::OneVOne);
    controller.Update(config);
    EXPECT_EQ(lifetimeCalls, 2);
    EXPECT_EQ(lifetimePlaylist, "1v1");
    {
        const auto history = state->history.GetSnapshot();
        EXPECT_TRUE(history->lifetimeMmr->timestamps.empty());
        EXPECT_TRUE(history->lifetimeMmr->ratings.empty());
    }

    controller.Update(config);
    EXPECT_EQ(lifetimeCalls, 2);
}

TEST_F(RmlUiControllerStateTest, EmptyGraphShowsAppropriateGuidanceWithoutNavigationControls) {
    auto state = std::make_shared<SessionState>();
    RmlUiController controller(state, nullptr);

    // Session Graph empty state
    state->history.Mutate([](auto& history) { history.showLifetimeGraph = false; });
    controller.Update(Config::Read());
    const std::string sessionHtml = RenderGraph(controller);
    EXPECT_EQ(sessionHtml.find("data-action='graph-pan"), std::string::npos);
    EXPECT_EQ(sessionHtml.find("data-action='graph-zoom"), std::string::npos);
    EXPECT_EQ(sessionHtml.find("data-action='graph-mode"), std::string::npos);
    EXPECT_NE(sessionHtml.find("No MMR data for 2v2 this session."), std::string::npos);
    EXPECT_NE(sessionHtml.find("Play a match to start plotting!"), std::string::npos);

    // Lifetime Graph empty state
    state->history.Mutate([](auto& history) { history.showLifetimeGraph = true; });
    controller.Update(Config::Read());
    const std::string lifetimeHtml = RenderGraph(controller);
    EXPECT_EQ(lifetimeHtml.find("data-action='graph-pan"), std::string::npos);
    EXPECT_EQ(lifetimeHtml.find("data-action='graph-zoom"), std::string::npos);
    EXPECT_EQ(lifetimeHtml.find("data-action='graph-mode"), std::string::npos);
    EXPECT_NE(lifetimeHtml.find("No lifetime MMR history in database yet."), std::string::npos);
    EXPECT_NE(lifetimeHtml.find("Play matches to populate database records!"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, LifetimeGraphKeepsLatestTwentyFiveDottedMatchesWithPanButtonsOnly) {
    auto state = std::make_shared<SessionState>();
    state->history.Mutate([](auto& history) {
        history.showLifetimeGraph = true;
        stores::LifetimeMmrSeries series;
        for (int mmr = 1200; mmr < 1250; ++mmr) {
            series.ratings.push_back(static_cast<float>(mmr));
            series.timestamps.push_back(mmr);
        }
        history.lifetimeMmr = std::make_shared<const stores::LifetimeMmrSeries>(std::move(series));
    });

    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());
    const std::string html = RenderGraph(controller);

    EXPECT_NE(html.find("26-50 of 50"), std::string::npos);
    EXPECT_NE(html.find("data-action='graph-pan-older'"), std::string::npos);
    EXPECT_NE(html.find("data-action='graph-pan-newer'"), std::string::npos);
    EXPECT_EQ(html.find("data-action='graph-zoom-in'"), std::string::npos);
    EXPECT_EQ(html.find("data-action='graph-zoom-out'"), std::string::npos);
    EXPECT_EQ(html.find("data-action='graph-mode'"), std::string::npos);
    EXPECT_NE(html.find("<mmrgraphlines class='graph-polyline'"), std::string::npos);
    EXPECT_EQ(html.find("graph-axis-label"), std::string::npos);
    EXPECT_NE(html.find("class='graph-point"), std::string::npos);
    const std::string baseline = "<mmrgraphlines class='graph-baseline' dashed='1'";
    const size_t baselinePos = html.find(baseline);
    ASSERT_NE(baselinePos, std::string::npos);
    EXPECT_EQ(html.find(baseline, baselinePos + baseline.size()), std::string::npos);
    EXPECT_EQ(html.find("class='graph-line baseline'"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, MmrGraphShowsLabeledDivisionBoundariesPerPlaylist) {
    auto state = std::make_shared<SessionState>();
    SeedGraph(*state, "2v2", {1180.0f, 1190.0f, 1200.0f}, 1200, "Champion II Div I");
    state->ui.graphMmrCategory.store(MmrCategory::TwoVTwo);
    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());

    const auto doubles = RankProgress::Compute(RankTiers::RankThresholdsForPlaylist("2v2"), 1200, "Champion II Div I");
    ASSERT_TRUE(doubles.next);
    std::string html = RenderGraph(controller);
    EXPECT_EQ(html.find("rank-progress"), std::string::npos);
    EXPECT_NE(html.find("graph-rank-line"), std::string::npos);
    EXPECT_NE(html.find("graph-band-label"), std::string::npos);
    EXPECT_NE(html.find("'>" + std::to_string(doubles.next->mmr) + "</div>"), std::string::npos);
    EXPECT_NE(html.find("mmrgraphlines"), std::string::npos);

    // Switching playlists swaps the table.
    SeedGraph(*state, "3v3", {1180.0f, 1190.0f, 1200.0f}, 0, "");
    state->ui.graphMmrCategory.store(MmrCategory::ThreeVThree);
    controller.Update(Config::Read());
    const auto standard = RankProgress::Compute(RankTiers::RankThresholdsForPlaylist("3v3"), 1200, "");
    ASSERT_TRUE(standard.next);
    html = RenderGraph(controller);
    EXPECT_NE(html.find(" starts at " + std::to_string(standard.next->mmr) + " MMR"), std::string::npos);
    EXPECT_EQ(html.find("estimate"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, SessionGraphStartsFromThePreSessionRating) {
    auto state = std::make_shared<SessionState>();
    SeedGraph(*state, "2v2", {1009.0f}, 1009, "");
    state->history.Mutate([](auto& history) { history.playlists["2v2"].initialMmr = 1000; });
    state->ui.graphMmrCategory.store(MmrCategory::TwoVTwo);
    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());
    std::string html = RenderGraph(controller);

    // One game still draws a segment: session start, then the game.
    const size_t polyline = html.find("points='");
    ASSERT_NE(polyline, std::string::npos);
    EXPECT_NE(html.find(';', polyline), std::string::npos);
    EXPECT_NE(html.find("graph-point start"), std::string::npos);
    EXPECT_NE(html.find("Session start \xC2\xB7 1000 MMR"), std::string::npos);
    EXPECT_NE(html.find("Game 1 \xC2\xB7 1009 MMR (+9)"), std::string::npos);
    EXPECT_EQ(html.find("graph-axis-label"), std::string::npos);

    SeedGraph(*state, "2v2", {1009.0f, 1000.0f}, 1000, "");
    controller.Update(Config::Read());
    html = RenderGraph(controller);
    EXPECT_NE(html.find("Game 2 \xC2\xB7 1000 MMR (-9)"), std::string::npos);

    // Without a rank table the generic value gridlines come back and no bands are drawn.
    SeedGraph(*state, "casual", {900.0f, 910.0f}, 910, "");
    state->ui.graphMmrCategory.store(MmrCategory::Casual);
    controller.Update(Config::Read());
    html = RenderGraph(controller);
    EXPECT_EQ(html.find("graph-band"), std::string::npos);
    EXPECT_NE(html.find("graph-gridline"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, MmrGraphOmitsRankLinesWithoutATableAndExplainsEmptyHistory) {
    auto state = std::make_shared<SessionState>();
    SeedGraph(*state, "casual", {900.0f, 910.0f}, 910, "");
    state->ui.graphMmrCategory.store(MmrCategory::Casual);
    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());
    std::string html = RenderGraph(controller);
    EXPECT_EQ(html.find("graph-rank-line"), std::string::npos);

    SeedGraph(*state, "2v2", {}, 0, "");
    state->ui.graphMmrCategory.store(MmrCategory::TwoVTwo);
    controller.Update(Config::Read());
    html = RenderGraph(controller);
    EXPECT_NE(html.find("No MMR data"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, PannedGraphUsesVisibleRatingsAndDisablesBoundaryActions) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1200, 1000));
    Config::Update([](ConfigData& config) {
        config.second_monitor_mode = true;
        config.dashboard_layout = DashboardLayout::DefaultLayout();
    },
                   true);
    auto state = std::make_shared<SessionState>();
    std::vector<float> ratings;
    for (int i = 0; i < 40; ++i)
        ratings.push_back(800.0f + i * 2.0f);
    SeedGraph(*state, "casual", std::move(ratings), 878, "");
    state->ui.graphMmrCategory.store(MmrCategory::Casual);
    state->history.Mutate([](auto& history) { history.playlists["casual"].initialMmr = 100; });
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 1000, 1.0f));
    controller.Update(Config::Read());
    controller.Render();

    auto* graph = DashboardRoot(controller)->QuerySelector("[data-widget='mmr-graph']");
    ASSERT_NE(graph, nullptr);
    auto* plot = graph->QuerySelector(".graph-wrap");
    ASSERT_NE(plot, nullptr);
    Rml::ElementList points;
    plot->QuerySelectorAll(points, ".graph-point");
    ASSERT_EQ(points.size(), 25u);
    const float firstY = points.front()->GetAbsoluteTop();
    const float lastY = points.back()->GetAbsoluteTop();
    EXPECT_GT(firstY - lastY, plot->GetOffsetHeight() * 0.5f);

    auto* newer = graph->QuerySelector("[data-action='graph-pan-newer']");
    ASSERT_NE(newer, nullptr);
    EXPECT_TRUE(newer->HasAttribute("disabled"));
    Click(controller, newer);
    EXPECT_EQ(state->ui.graphOffset.load(), 0);

    for (int offset : {5, 10, 15}) {
        auto* older = DashboardRoot(controller)->QuerySelector("[data-action='graph-pan-older']");
        ASSERT_NE(older, nullptr);
        EXPECT_FALSE(older->HasAttribute("disabled"));
        Click(controller, older);
        controller.Update(Config::Read());
        controller.Render();
        EXPECT_EQ(state->ui.graphOffset.load(), offset);
    }
    auto* older = DashboardRoot(controller)->QuerySelector("[data-action='graph-pan-older']");
    ASSERT_NE(older, nullptr);
    EXPECT_TRUE(older->HasAttribute("disabled"));
    Click(controller, older);
    EXPECT_EQ(state->ui.graphOffset.load(), 15);
}

TEST_F(RmlUiControllerStateTest, LifetimeGraphDefaultSwitchesBothSurfacesAndAllowsTemporaryOverride) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";

    for (const bool dashboard : {false, true}) {
        SCOPED_TRACE(dashboard);
        Config::Update([dashboard](ConfigData& c) {
            c.second_monitor_mode = dashboard;
            c.graph_default_lifetime = false;
            WidgetSettings::SetEnabled(c, DashboardLayout::WidgetId::MmrGraph, dashboard, true, 1280, 900);
        },
                       false);
        auto state = std::make_shared<SessionState>();
        state->ui.showMenu.store(true);
        state->history.Mutate([](auto& history) {
            history.playlists["2v2"].samples = {1200.0f, 1210.0f};
            history.lifetimeMmr = std::make_shared<const stores::LifetimeMmrSeries>(stores::LifetimeMmrSeries{{1700000000, 1700000060}, {1500.0f, 1510.0f}});
        });
        RmlUiController controller(state, nullptr);
        ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
        SetSettingsPage(controller, 8);
        controller.Update(Config::Read(), true);
        const auto graphRoot = [&]() { return dashboard ? DashboardRoot(controller) : OverlayRoot(controller); };
        ASSERT_NE(graphRoot()->QuerySelector(".graph-wrap"), nullptr);
        EXPECT_NE(graphRoot()->GetInnerRML().find("1210 MMR"), std::string::npos);
        EXPECT_EQ(graphRoot()->GetInnerRML().find("1510 MMR"), std::string::npos);

        auto* toggle = SettingsRoot(controller)->QuerySelector("[data-setting='graph_default_lifetime']");
        ASSERT_NE(toggle, nullptr);
        state->ui.graphOffset.store(10);
        Rml::Dictionary parameters;
        parameters["checked"] = true;
        toggle->DispatchEvent("change", parameters);
        controller.Update(Config::Read());
        controller.Render();
        EXPECT_TRUE(Config::Read().graph_default_lifetime);
        EXPECT_EQ(state->ui.graphOffset.load(), 0);
        EXPECT_NE(graphRoot()->GetInnerRML().find("1510 MMR"), std::string::npos);
        EXPECT_EQ(graphRoot()->GetInnerRML().find("1210 MMR"), std::string::npos);

        if (const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR"); dir && *dir) {
            std::filesystem::create_directories(dir);
            toggle = SettingsRoot(controller)->QuerySelector("[data-setting='graph_default_lifetime']");
            ASSERT_NE(toggle, nullptr);
            toggle->ScrollIntoView();
            const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            warp.context->ClearRenderTargetView(warp.target.Get(), clear);
            controller.Render();
            std::string error;
            const auto path = std::filesystem::path(dir) / (dashboard ? "lifetime-default-dashboard.png" : "lifetime-default-overlay.png");
            EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, 1280, 900, 0.0f, path.wstring(), error)) << error;
        }

        InputManager::HandleHotKeyAction(*state, InputManager::HotKeyLifetimeGraph, true, true, nullptr);
        Config::Update([](ConfigData& c) { c.show_session_goals = !c.show_session_goals; }, false);
        controller.Update(Config::Read(), true);
        EXPECT_TRUE(Config::Read().graph_default_lifetime);
        EXPECT_NE(graphRoot()->GetInnerRML().find("1210 MMR"), std::string::npos);
        EXPECT_EQ(graphRoot()->GetInnerRML().find("1510 MMR"), std::string::npos);

        toggle = SettingsRoot(controller)->QuerySelector("[data-setting='graph_default_lifetime']");
        ASSERT_NE(toggle, nullptr);
        parameters["checked"] = false;
        toggle->DispatchEvent("change", parameters);
        controller.Update(Config::Read());
        EXPECT_FALSE(Config::Read().graph_default_lifetime);
        EXPECT_NE(graphRoot()->GetInnerRML().find("1210 MMR"), std::string::npos);
        EXPECT_EQ(graphRoot()->GetInnerRML().find("1510 MMR"), std::string::npos);
    }
}

TEST_F(RmlUiControllerStateTest, RenderSnapshotSharesImmutableLifetimeSeries) {
    auto state = std::make_shared<SessionState>();
    state->liveMatch->SetLocalPrimaryId("Steam|A");
    const auto request = state->history.RequestLifetimeMmr("Steam|A", "2v2");
    state->history.PublishLifetimeMmr(request, {1}, {1200.0f});
    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());
    const auto before = Snapshot(controller).lifetimeMmr;
    EXPECT_EQ(before, state->history.GetSnapshot()->lifetimeMmr);
    state->history.SetShowLifetimeGraph(true);
    controller.Update(Config::Read());
    EXPECT_EQ(Snapshot(controller).lifetimeMmr, before);
    state->history.PublishLifetimeMmr(request, {2}, {1210.0f});
    controller.Update(Config::Read());
    EXPECT_EQ(Snapshot(controller).lifetimeMmr, state->history.GetSnapshot()->lifetimeMmr);
    EXPECT_NE(Snapshot(controller).lifetimeMmr, before);
    EXPECT_EQ(before->ratings, std::vector<float>{1200.0f});
}

TEST_F(RmlUiControllerStateTest, RankBandsUseBottomAlignedLabelsAndFullWidthPlot) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1100, 620));
    auto state = std::make_shared<SessionState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1100, 620, 1.0f));
    ConfigData config = Config::Read();
    config.use_roman_numerals = true;
    const std::vector<std::pair<std::string, std::vector<float>>> examples = {
        {"one-game", {1205.0f}},
        {"promotion", {1184.0f, 1198.0f, 1208.0f, 1199.0f, 1217.0f, 1230.0f, 1244.0f, 1257.0f}},
        {"long-session", {1190.0f, 1200.0f, 1191.0f, 1204.0f, 1217.0f, 1205.0f, 1216.0f, 1225.0f, 1237.0f, 1228.0f, 1238.0f, 1250.0f, 1262.0f, 1251.0f, 1263.0f, 1275.0f, 1287.0f, 1277.0f, 1289.0f, 1301.0f, 1314.0f, 1303.0f, 1315.0f, 1326.0f, 1338.0f}}};
    for (const auto& [name, ratings] : examples) {
        SCOPED_TRACE(name);
        SeedGraph(*state, "2v2", ratings, static_cast<int>(ratings.back()), "");
        state->history.Mutate([&](auto& history) { history.playlists["2v2"].initialMmr = static_cast<int>(ratings.front()) - 10; });
        controller.Update(config, true);
        auto* root = OverlayRoot(controller);
        root->SetInnerRML("<div id='rank-graph-preview' class='card' style='position:absolute;left:20dp;top:20dp;width:390dp;padding:12dp'>"
                          "<div class='card-title'>MMR Graph</div>" +
                          RenderGraph(controller) + "</div>"
                                                    "<div id='rank-graph-wide' class='card' style='position:absolute;left:460dp;top:20dp;width:580dp;padding:12dp'>"
                                                    "<div class='card-title'>MMR Graph</div>" +
                          RenderGraph(controller) + "</div>");
        RmlContext(controller)->Update();
        const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        warp.context->ClearRenderTargetView(warp.target.Get(), clear);
        controller.Render();
        Rml::ElementList cards;
        root->QuerySelectorAll(cards, ".card");
        ASSERT_EQ(cards.size(), 2u);
        for (auto* card : cards) {
            auto* plot = card->QuerySelector(".graph-wrap");
            ASSERT_NE(plot, nullptr);
            auto* area = plot->QuerySelector(".graph-plot");
            auto* line = plot->QuerySelector(".graph-polyline");
            ASSERT_NE(area, nullptr);
            ASSERT_NE(line, nullptr);
            Rml::ElementList labels, points;
            plot->QuerySelectorAll(labels, ".graph-band-label");
            plot->QuerySelectorAll(points, ".graph-point");
            ASSERT_FALSE(labels.empty());
            ASSERT_FALSE(points.empty());
            for (auto* label : labels) {
                auto* band = label->GetParentNode();
                EXPECT_GE(label->GetAbsoluteTop(), band->GetAbsoluteTop() - 1.0f);
                EXPECT_NEAR(label->GetAbsoluteTop() + label->GetOffsetHeight(),
                            band->GetAbsoluteTop() + band->GetOffsetHeight() - 2.0f, 2.0f);
            }
            EXPECT_LT(points.front()->GetAbsoluteLeft() - area->GetAbsoluteLeft(), area->GetOffsetWidth() * 0.08f);
            EXPECT_GT(points.back()->GetAbsoluteLeft() - area->GetAbsoluteLeft(), area->GetOffsetWidth() * 0.9f);
            std::istringstream encoded(line->GetAttribute<Rml::String>("points", ""));
            for (auto* point : points) {
                float x, y;
                char comma;
                ASSERT_TRUE(bool(encoded >> x >> comma >> y));
                ASSERT_EQ(comma, ',');
                if (encoded.peek() == ';') encoded.get();
                EXPECT_NEAR(point->GetAbsoluteLeft() + point->GetOffsetWidth() * 0.5f,
                            line->GetAbsoluteLeft() + x * line->GetOffsetWidth(), 1.5f);
                EXPECT_NEAR(point->GetAbsoluteTop() + point->GetOffsetHeight() * 0.5f,
                            line->GetAbsoluteTop() + y * line->GetOffsetHeight(), 1.5f);
            }
            EXPECT_NEAR(plot->GetAbsoluteTop() + plot->GetOffsetHeight() -
                            (area->GetAbsoluteTop() + area->GetOffsetHeight()),
                        1.0f, 1.0f);
            EXPECT_NEAR(area->GetAbsoluteTop() - plot->GetAbsoluteTop(), 1.0f, 1.0f);
            Rml::ElementList bands;
            area->QuerySelectorAll(bands, ".graph-band");
            ASSERT_FALSE(bands.empty());
            float top = area->GetAbsoluteTop();
            for (auto* band : bands) {
                EXPECT_NEAR(band->GetAbsoluteLeft(), area->GetAbsoluteLeft(), 1.0f);
                EXPECT_NEAR(band->GetOffsetWidth(), area->GetOffsetWidth(), 1.0f);
                EXPECT_NEAR(band->GetAbsoluteTop(), top, 2.0f);
                top = band->GetAbsoluteTop() + band->GetOffsetHeight();
            }
            EXPECT_NEAR(top, area->GetAbsoluteTop() + area->GetOffsetHeight(), 2.0f);
            EXPECT_EQ(plot->QuerySelector(".graph-axis-label"), nullptr);
        }
        if (const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR"); dir && *dir) {
            std::filesystem::create_directories(dir);
            std::string error;
            EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, 1100, 325, 0.0f,
                                                                (std::filesystem::path(dir) / ("rank-graph-" + name + ".png")).wstring(), error))
                << error;
        }
    }
}

TEST_F(RmlUiControllerStateTest, DashboardGraphResizePersistsAndSurvivesLiveRefresh) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 1000));
    Config::Update([](ConfigData& c) {
        c.second_monitor_mode = true;
        c.ui_scale = 1.0f;
        c.dashboard_layout = DashboardLayout::DefaultLayout();
    },
                   false);
    auto state = std::make_shared<SessionState>();
    SeedGraph(*state, "2v2", {1180.0f, 1190.0f, 1200.0f}, 1200, "Champion II Div I");
    state->ui.graphMmrCategory.store(MmrCategory::TwoVTwo);
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 1000, 1.0f));
    controller.Update(Config::Read(), true);
    controller.Render();
    const auto graph = [&] { return DashboardRoot(controller)->QuerySelector(".graph-wrap"); };
    auto* handle = DashboardRoot(controller)->QuerySelector("[data-action='graph-resize']");
    ASSERT_NE(handle, nullptr);
    ASSERT_NE(graph(), nullptr);
    EXPECT_NEAR(graph()->GetOffsetHeight(), 220.0f, 2.0f);
    Rml::Dictionary parameters;
    parameters["mouse_x"] = 800.0f;
    parameters["mouse_y"] = 500.0f;
    handle->DispatchEvent("mousedown", parameters);
    parameters["mouse_y"] = 700.0f;
    handle->DispatchEvent("mousemove", parameters);
    controller.Render();
    EXPECT_NEAR(graph()->GetOffsetHeight(), 420.0f, 2.0f);
    handle->DispatchEvent("mouseup", parameters);
    controller.Update(Config::Read(), true);
    controller.Render();
    const auto config = Config::Read();
    auto placement = std::find_if(config.dashboard_layout.widgets.begin(), config.dashboard_layout.widgets.end(),
                                  [](const auto& w) { return w.id == DashboardLayout::WidgetId::MmrGraph; });
    ASSERT_NE(placement, config.dashboard_layout.widgets.end());
    EXPECT_NEAR(placement->height, 420.0f, 2.0f);
    ASSERT_NE(graph(), nullptr);
    EXPECT_NEAR(graph()->GetOffsetHeight(), 420.0f, 2.0f);
    SeedGraph(*state, "2v2", {1180.0f, 1190.0f, 1200.0f, 1210.0f}, 1210, "Champion II Div I");
    controller.Update(Config::Read());
    controller.Render();
    EXPECT_NEAR(graph()->GetOffsetHeight(), 420.0f, 2.0f);
    EXPECT_NE(graph()->GetInnerRML().find("1210 MMR"), std::string::npos);
    EXPECT_EQ(DashboardLayout::GraphHeight(-5.0f), 220.0f);
    EXPECT_EQ(DashboardLayout::GraphHeight(100.0f), 190.0f);
    EXPECT_EQ(DashboardLayout::GraphHeight(9999.0f), 720.0f);
    auto* area = graph()->QuerySelector(".graph-plot");
    ASSERT_NE(area, nullptr);
    EXPECT_NEAR(graph()->GetAbsoluteTop() + graph()->GetOffsetHeight() -
                    (area->GetAbsoluteTop() + area->GetOffsetHeight()),
                1.0f, 1.0f);
    EXPECT_NEAR(area->GetAbsoluteTop() - graph()->GetAbsoluteTop(), 1.0f, 1.0f);
    EXPECT_EQ(graph()->QuerySelector(".graph-axis-label"), nullptr);
    if (const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR"); dir && *dir) {
        std::filesystem::create_directories(dir);
        graph()->ScrollIntoView();
        const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        warp.context->ClearRenderTargetView(warp.target.Get(), clear);
        controller.Render();
        std::string error;
        EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, 1280, 1000, 0.0f,
                                                            (std::filesystem::path(dir) / "resized-graph.png").wstring(), error))
            << error;
    }
}

TEST_F(RmlUiControllerStateTest, ViewingGraphAccountDoesNotChangeRecordingIdentity) {
    auto state = std::make_shared<SessionState>();
    Config::Update([](ConfigData& c) { c.last_primary_id = "Steam|A"; }, false);
    state->liveMatch->SetLocalPrimaryId("Steam|A");
    state->history.Mutate([](auto& h) {
        h.SelectMmrOwner("Steam|A");
        h.playlists["2v2"].samples = {1000.0f, 1010.0f};
        h.SelectMmrOwner("Steam|B");
        h.playlists["2v2"].samples = {1500.0f, 1510.0f};
        h.SelectMmrOwner("Steam|A");
    });
    std::string requestedAccount;
    DatabaseHooks hooks;
    hooks.onAsyncGetLifetimeMmr = [&](const std::string& account, const std::string&) { requestedAccount = account; };
    auto db = std::make_shared<DatabaseManager>(state, std::move(hooks));
    RmlUiController controller(state, db);
    controller.Update(Config::Read());
    EXPECT_EQ(requestedAccount, "Steam|A");
    state->history.SetGraphAccount("Steam|B", true);
    controller.Update(Config::Read());
    EXPECT_EQ(requestedAccount, "Steam|B");
    EXPECT_EQ(Config::Read().last_primary_id, "Steam|A");
    EXPECT_EQ(state->liveMatch->GetSnapshot()->myPrimaryId, "Steam|A");
    EXPECT_TRUE(Snapshot(controller).showLifetimeGraph);
    state->history.SetShowLifetimeGraph(false);
    controller.Update(Config::Read());
    EXPECT_NE(RenderGraph(controller).find("1510 MMR"), std::string::npos);
    EXPECT_EQ(RenderGraph(controller).find("1010 MMR"), std::string::npos);
    state->history.SetGraphAccount("");
    controller.Update(Config::Read());
    EXPECT_EQ(requestedAccount, "Steam|A");
    EXPECT_NE(RenderGraph(controller).find("1010 MMR"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, DashboardGraphUsesOnlyPlaylistSelectorAndLifetimeShortcut) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 900));
    Config::Update([](ConfigData& c) {
        c.second_monitor_mode = true;
        c.graph_follow_current_playlist = true;
        c.graph_mmr_category = "2v2";
        c.graph_default_lifetime = false;
        c.key_lifetime_graph = VK_F9;
        c.dashboard_layout = DashboardLayout::DefaultLayout();
    },
                   false);
    auto state = std::make_shared<SessionState>();
    SeedGraph(*state, "2v2", {1180.0f, 1190.0f}, 1190, "");
    SeedGraph(*state, "1v1", {1010.0f, 1020.0f}, 1020, "");
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    controller.Update(Config::Read(), true);
    controller.Render();
    const auto select = [&](const char* key) {
        return dynamic_cast<Rml::ElementFormControl*>(DashboardRoot(controller)->QuerySelector(std::string("[data-setting='") + key + "']"));
    };
    EXPECT_EQ(select("graph_account"), nullptr);
    EXPECT_EQ(select("graph_mode"), nullptr);
    EXPECT_EQ(DashboardRoot(controller)->QuerySelector("[data-action='graph-follow']"), nullptr);
    ASSERT_NE(select("graph_playlist"), nullptr);
    auto* graphCard = DashboardRoot(controller)->QuerySelector("[data-widget='mmr-graph']");
    ASSERT_NE(graphCard, nullptr);
    Rml::ElementList controls;
    graphCard->QuerySelectorAll(controls, ".widget-controls");
    EXPECT_EQ(controls.size(), 1u);
    EXPECT_NE(graphCard->GetInnerRML().find("Session (F9)"), std::string::npos);
    select("graph_playlist")->SetValue("1v1");
    controller.Update(Config::Read(), false);
    controller.Render();
    EXPECT_EQ(state->ui.graphMmrCategory.load(), MmrCategory::OneVOne);
    EXPECT_EQ(Config::Read().graph_mmr_category, "2v2");
    EXPECT_NE(RenderGraph(controller).find("1020 MMR"), std::string::npos);
    InputManager::HandleHotKeyAction(*state, InputManager::HotKeyLifetimeGraph, true, false, nullptr);
    controller.Update(Config::Read(), false);
    EXPECT_TRUE(state->history.GetSnapshot()->showLifetimeGraph);
    EXPECT_FALSE(Config::Read().graph_default_lifetime);
    graphCard = DashboardRoot(controller)->QuerySelector("[data-widget='mmr-graph']");
    ASSERT_NE(graphCard, nullptr);
    EXPECT_NE(graphCard->GetInnerRML().find("Lifetime (F9)"), std::string::npos);
    InputManager::HandleHotKeyAction(*state, InputManager::HotKeyLifetimeGraph, true, false, nullptr);
    controller.Update(Config::Read(), false);
    EXPECT_FALSE(state->history.GetSnapshot()->showLifetimeGraph);
    EXPECT_TRUE(Config::Read().graph_follow_current_playlist);
    EXPECT_EQ(Config::Read().graph_mmr_category, "2v2");
}

TEST_F(RmlUiControllerStateTest, LifetimeGraphDistinguishesEstimatedLossFromConfirmedRecovery) {
    auto state = std::make_shared<SessionState>();
    state->ui.graphMmrCategory.store(MmrCategory::TwoVTwo);
    state->history.Mutate([](auto& history) {
        history.showLifetimeGraph = true;
        history.lifetimeMmr = std::make_shared<const stores::LifetimeMmrSeries>(
            stores::LifetimeMmrSeries{{1, 2, 3, 4}, {1236.0f, 1227.0f, 1236.0f, 1244.0f}, {false, true, false, false}});
    });
    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());
    const auto html = RenderGraph(controller);
    EXPECT_NE(html.find("class='graph-point loss estimated'"), std::string::npos);
    EXPECT_NE(html.find("class='graph-point win'"), std::string::npos);
    EXPECT_NE(html.find("1227 MMR (-9)"), std::string::npos);
    EXPECT_NE(html.find("estimated MMR"), std::string::npos);
    EXPECT_EQ(html.find("pending Tracker confirmation"), std::string::npos);
    EXPECT_EQ(html.find("class='graph-point neutral estimated'"), std::string::npos);
}
