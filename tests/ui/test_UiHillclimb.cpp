#include "RmlUiControllerStateFixture.hpp"

namespace {
    int Choices(Rml::Element& element) {
        Rml::ElementList controls;
        element.QuerySelectorAll(controls, "button, input, select");
        return static_cast<int>(std::count_if(controls.begin(), controls.end(), [](Rml::Element* control) {
            return control->IsVisible() && control->GetOffsetWidth() > 0 && control->GetOffsetHeight() > 0;
        }));
    }
}

TEST_F(RmlUiControllerStateTest, SettingsTaskPaths) {
    struct Task {
        const char* name;
        int page;
        const char* target;
    };
    constexpr Task tasks[] = {
        {"display", 0, "[data-setting='display_mode']"},
        {"preset", 6, "[data-setting='layout_preset']"},
        {"position", 6, "[data-action='overlay-edit-toggle']"},
        {"cards", 6, "[data-action='toggle-card-details']"},
        {"keys", 3, "[data-action='capture-bind']"},
        {"size", 2, "[data-setting='ui_scale']"},
        {"account", 4, "[data-action='camera-preset-import']"},
        {"privacy", 5, "[data-setting='optin_summaries']"},
        {"repair", 10, "[data-setting='stats_api_startup_behavior']"},
        {"ranks", 8, "[data-setting='graph_default_lifetime']"},
        {"stats", 7, "[data-setting='reset_session_on_close']"},
        {"units", 11, "[data-setting='speed_units']"},
        {"reminders", 1, "[data-setting='season_reminder_days']"},
        {"replays", 9, "[data-setting='analyze_saved_replays']"},
        {"streaming", 12, "[data-setting='streaming_enabled']"},
    };
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1440, 900));
    Config::Update([](ConfigData& c) {
        c = ConfigData{};
        c.onboarding_completed = c.account_link_prompt_shown = c.optin_prompt_shown = true;
        c.privacy_policy_accepted_version = Config::CurrentPrivacyPolicyVersion;
        c.terms_accepted_version = Config::CurrentTermsVersion;
    },
                   false);
    for (const auto& task : tasks) {
        SCOPED_TRACE(task.name);
        auto state = std::make_shared<UiState>();
        state->ui.showMenu = true;
        RmlUiController ui(state, nullptr);
        ASSERT_TRUE(ui.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1440, 900, 1.0f));
        ui.Update(Config::Read());
        ui.Render();
        auto* root = SettingsRoot(ui);
        ASSERT_NE(root, nullptr);
        const auto find = [&](const std::string& selector) {
            auto* control = root->QuerySelector(selector);
            return control && control->IsVisible() && control->GetOffsetWidth() > 0 && control->GetOffsetHeight() > 0 ? control : nullptr;
        };
        int steps = 0;
        const auto visit = [&](Rml::Element* link) {
            link->Click();
            ui.Update(Config::Read(), false);
            ui.Render();
            ++steps;
        };
        if (task.page == 0) {
            RecordProperty("home_choices", Choices(*root));
            auto* nav = find(".settings-nav");
            ASSERT_NE(nav, nullptr);
            RecordProperty("home_navigation", Choices(*nav));
        }
        if (!find(task.target)) {
            const auto selector = "[data-action='settings-page'][data-page='" + std::to_string(task.page) + "']";
            if (!find(selector)) {
                auto* more = find("[data-action='settings-more']");
                ASSERT_NE(more, nullptr);
                visit(more);
            }
            auto* destination = find(selector);
            ASSERT_NE(destination, nullptr);
            visit(destination);
        }
        auto* target = find(task.target);
        EXPECT_NE(target, nullptr);
        if (target) EXPECT_FALSE(target->HasAttribute("disabled"));
        auto* page = find(".settings-page");
        ASSERT_NE(page, nullptr);
        EXPECT_LE(page->GetScrollWidth(), page->GetClientWidth() + 1);
        EXPECT_NE(find("[data-action='close-settings']"), nullptr);
        RecordProperty(std::string("steps_") + task.name, steps);
        RecordProperty(std::string("choices_") + task.name, Choices(*page));
    }
}
