#include <gtest/gtest.h>

#include "core/config/Config.hpp"
#include "platform/InputManager.hpp"
#include "ui/UiState.hpp"
#include "ui/rml/services/ShortcutBindings.hpp"
#include "ui/rml/settings/SettingsPages.hpp"
#include "utils/Storage.hpp"

namespace {

    constexpr int kLeftStickUp = 22;
    constexpr int kLeftStickLeft = 24;
    constexpr int kRightStickUp = 26;
    constexpr int kRightStickRight = 29;

    class ControllerBindingsConfigTest : public ::testing::Test {
      protected:
        void SetUp() override {
            Storage::InitializeEnvironment();
            originalConfig_ = Config::Read();
        }

        void TearDown() override {
            Config::Update([this](ConfigData& config) {
                config = originalConfig_;
            });
        }

        ConfigData originalConfig_;
    };

    TEST(ControllerSelectionTest, AHotPluggedMappedPadWinsUnlessThePlayerPickedAJoystick) {
        const ControllerDevice wheel{"wheel", "Wheel", 23, false};
        const ControllerDevice pad{"pad", "Gamepad", 17, true};
        const auto available = [](int) { return true; };
        EXPECT_EQ(InputBindings::SelectDevice({wheel}, "", available), 0);
        EXPECT_EQ(InputBindings::SelectDevice({wheel, pad}, "", available), 1);
        EXPECT_EQ(InputBindings::SelectDevice({pad, wheel}, "", available), 0);
        EXPECT_EQ(InputBindings::SelectDevice({pad, wheel}, wheel.id, available), 1);
        EXPECT_EQ(InputBindings::SelectDevice({pad}, wheel.id, available), -1);
        EXPECT_EQ(InputBindings::SelectDevice({pad, wheel}, "", [](int i) { return i == 1; }), 1);
    }

    TEST(ControllerSelectionTest, DeviceChangesClearStalePressesButRoutineScansDoNot) {
        UiState state;
        const ControllerDevice pad{"pad", "Controller", 5, true};
        const ControllerDevice stick{"stick", "Flight stick", 8, false};
        ASSERT_TRUE(InputBindings::ApplyDevice(state, &pad));
        state.status->lastControllerButtonPressed.store(22);
        state.status->lastRawControllerButtonPressed.store(7);
        EXPECT_FALSE(InputBindings::ApplyDevice(state, &pad));
        EXPECT_EQ(state.status->lastControllerButtonPressed.load(), 22);
        ASSERT_TRUE(InputBindings::ApplyDevice(state, &stick));
        EXPECT_FALSE(state.ui.controllerIsGameController);
        EXPECT_EQ(state.ui.controllerDebugName, "Flight stick");
        EXPECT_EQ(state.status->lastControllerButtonPressed.load(), -1);
        EXPECT_EQ(state.status->lastRawControllerButtonPressed.load(), -1);
        state.status->lastRawControllerButtonPressed.store(19);
        InputBindings::ApplyDevice(state, nullptr);
        EXPECT_EQ(state.status->lastRawControllerButtonPressed.load(), -1);
        EXPECT_FALSE(state.ui.controllerConnected);
        EXPECT_TRUE(state.ui.controllerDebugName.empty());
    }

    TEST(ControllerSelectionTest, RawButton22NeverInheritsAStickAndEachDeviceKeepsItsChanges) {
        ConfigData config;
        const ControllerDevice pad{"pad", "Gamepad", 21, true};
        const ControllerDevice stick{"stick", "Joystick", 47, false};
        config.gamepad_cycle = kLeftStickUp;
        InputBindings::SwitchProfile(config, pad);
        config.gamepad_expand = kRightStickRight;
        InputBindings::SwitchProfile(config, stick);
        EXPECT_EQ(config.gamepad_cycle, -1);
        EXPECT_EQ(config.gamepad_cycle_raw_button, -1);
        EXPECT_EQ(config.gamepad_expand, -1);
        EXPECT_TRUE(config.gamepad_overlay_raw);
        EXPECT_EQ(config.gamepad_overlay_raw_button, 4);
        config.gamepad_session_raw = true;
        config.gamepad_session_raw_button = 22;
        InputBindings::SwitchProfile(config, pad);
        EXPECT_EQ(config.gamepad_cycle, kLeftStickUp);
        EXPECT_EQ(config.gamepad_expand, kRightStickRight);
        EXPECT_FALSE(config.gamepad_session_raw);
        EXPECT_EQ(config.gamepad_session_raw_button, -1);
        InputBindings::SwitchProfile(config, stick);
        EXPECT_TRUE(config.gamepad_session_raw);
        EXPECT_EQ(config.gamepad_session_raw_button, 22);
        EXPECT_EQ(config.gamepad_cycle, -1);
    }

    TEST(ControllerSelectionTest, ReconnectRestoresFallbackEvenIfItWasTheFirstDevice) {
        ConfigData config;
        config.gamepad_overlay_raw = true;
        config.gamepad_overlay_raw_button = 14;
        InputBindings::SwitchProfile(config, {"raw", "Joystick", 0, false});
        config.gamepad_overlay_raw_button = 31;
        InputBindings::SwitchProfile(config, {"pad", "Controller", 1, true});
        EXPECT_EQ(config.gamepad_overlay_raw_button, 14);
        config.gamepad_overlay_raw = false;
        config.gamepad_overlay = 3;
        InputBindings::SwitchProfile(config, {"raw", "Joystick", 2, false});
        EXPECT_TRUE(config.gamepad_overlay_raw);
        EXPECT_EQ(config.gamepad_overlay_raw_button, 31);
        InputBindings::SwitchProfile(config, {"pad", "Controller", 3, true});
        EXPECT_FALSE(config.gamepad_overlay_raw);
        EXPECT_EQ(config.gamepad_overlay, 3);
    }

    TEST(ShortcutControlsTest, DisplaysCurrentHoldCombinationsAndWarnsWhenCleared) {
        auto state = std::make_shared<UiState>();
        state->ui.controllerConnected = true;
        state->ui.controllerIsGameController = true;
        ConfigData config;
        config.gamepad_overlay = kLeftStickLeft;
        config.gamepad_cycle = 0;
        config.gamepad_expand = 1;
        config.gamepad_session = 2;
        config.gamepad_menu = 3;
        auto render = [&] { return SettingsPages::RenderShortcuts(config, state, BindCaptureTarget::None, false); };
        auto html = render();
        EXPECT_NE(html.find("Hold Left Stick Left + A"), std::string::npos);
        EXPECT_NE(html.find("Hold Left Stick Left + B"), std::string::npos);
        EXPECT_NE(html.find("Hold Left Stick Left + X"), std::string::npos);
        EXPECT_EQ(html.find("Hold Left Stick Left + Y"), std::string::npos);
        state->ui.controllerIsGameController = false;
        config.gamepad_overlay_raw = true;
        config.gamepad_overlay_raw_button = 23;
        config.gamepad_session_raw = true;
        config.gamepad_session_raw_button = 8;
        EXPECT_NE(render().find("Hold Raw Button 23 + Raw Button 8"), std::string::npos);
        EXPECT_EQ(ShortcutBindings::Find(config, "Raw Button 23 + Raw Button 8"), BindCaptureTarget::GamepadSession);
        config.gamepad_overlay_raw_button = -1;
        EXPECT_NE(render().find("Bind Show overlay"), std::string::npos);
    }

    TEST(ShortcutControlsTest, SearchTracksRebindingsAndNamesTheKeyOmniStatsPresses) {
        ConfigData config;
        EXPECT_EQ(ShortcutBindings::Find(config, "F7"), BindCaptureTarget::KeyExpand);
        config.key_expand = VK_F10;
        config.key_menu_global = VK_F11;
        EXPECT_EQ(ShortcutBindings::Find(config, "F7"), BindCaptureTarget::None);
        EXPECT_EQ(ShortcutBindings::Find(config, "f10"), BindCaptureTarget::KeyExpand);
        EXPECT_EQ(ShortcutBindings::Find(config, "Expand live stats"), BindCaptureTarget::KeyExpand);
        EXPECT_EQ(ShortcutBindings::Find(config, "controller expand live stats"), BindCaptureTarget::GamepadExpand);
        EXPECT_EQ(ShortcutBindings::Find(config, "Ctrl+Shift+F11"), BindCaptureTarget::KeyGlobalMenu);
        EXPECT_EQ(ShortcutBindings::Find(config, "Save replay"), BindCaptureTarget::KeySaveReplay);
        const auto html = SettingsPages::RenderShortcuts(config, nullptr, BindCaptureTarget::None, false);
        EXPECT_NE(html.find("Medal"), std::string::npos);
        EXPECT_NE(html.find("OmniStats presses"), std::string::npos);
        EXPECT_NE(html.find("Ctrl+Shift+F11"), std::string::npos);
        config.key_session = VK_F4;
        EXPECT_EQ(SettingsPages::RenderShortcuts(config, nullptr, BindCaptureTarget::None, false).find("Medal"), std::string::npos);
    }

    TEST(ControllerBindingsDefaultsTest, NewActionsRemainUnboundByDefault) {
        const ConfigData defaults;

        EXPECT_EQ(defaults.gamepad_overlay, 4);
        EXPECT_FALSE(defaults.gamepad_overlay_raw);
        EXPECT_EQ(defaults.gamepad_overlay_raw_button, 4);

        EXPECT_EQ(defaults.gamepad_cycle, -1);
        EXPECT_FALSE(defaults.gamepad_cycle_raw);
        EXPECT_EQ(defaults.gamepad_cycle_raw_button, -1);

        EXPECT_EQ(defaults.gamepad_expand, -1);
        EXPECT_FALSE(defaults.gamepad_expand_raw);
        EXPECT_EQ(defaults.gamepad_expand_raw_button, -1);

        EXPECT_EQ(defaults.gamepad_session, -1);
        EXPECT_FALSE(defaults.gamepad_session_raw);
        EXPECT_EQ(defaults.gamepad_session_raw_button, -1);

        EXPECT_EQ(defaults.gamepad_menu, -1);
        EXPECT_FALSE(defaults.gamepad_menu_raw);
        EXPECT_EQ(defaults.gamepad_menu_raw_button, -1);
    }

    TEST_F(ControllerBindingsConfigTest, RestoresTheInactiveDeviceAfterSavingAndReloading) {
        const ControllerDevice stick{"raw:fixture", "Joystick", 1, false};
        const ControllerDevice pad{"pad:fixture", "Controller", 2, true};
        Config::Update([&](ConfigData& c) {
            c.gamepad_profiles.clear();
            InputBindings::SwitchProfile(c, stick);
            c.gamepad_session_raw = true;
            c.gamepad_session_raw_button = 29;
            InputBindings::SwitchProfile(c, pad);
            c.gamepad_device = pad.id;
            c.gamepad_session_raw = false;
            c.gamepad_session = kLeftStickUp;
        },
                       false);
        Config::Save();
        Config::Update([](ConfigData& c) {
            c.gamepad_profiles.clear();
            c.gamepad_device.clear();
            c.gamepad_session = -1;
        },
                       false);
        Config::Load();
        auto loaded = Config::Read();
        EXPECT_EQ(loaded.gamepad_device, pad.id);
        EXPECT_EQ(loaded.gamepad_session, kLeftStickUp);
        InputBindings::SwitchProfile(loaded, stick);
        EXPECT_TRUE(loaded.gamepad_session_raw);
        EXPECT_EQ(loaded.gamepad_session_raw_button, 29);
    }

    TEST_F(ControllerBindingsConfigTest, PersistsStandardRawAndStickBindings) {
        Config::Update([](ConfigData& config) {
            config.gamepad_overlay = kLeftStickUp;
            config.gamepad_overlay_raw = false;
            config.gamepad_overlay_raw_button = -1;

            config.gamepad_cycle = kRightStickRight;
            config.gamepad_cycle_raw = false;
            config.gamepad_cycle_raw_button = -1;

            config.gamepad_expand = -1;
            config.gamepad_expand_raw = true;
            config.gamepad_expand_raw_button = 9;

            config.gamepad_session = kLeftStickLeft;
            config.gamepad_session_raw = false;
            config.gamepad_session_raw_button = -1;

            config.gamepad_menu = kRightStickUp;
            config.gamepad_menu_raw = true;
            config.gamepad_menu_raw_button = 7;
        },
                       false);
        Config::Save();

        Config::Update([](ConfigData& config) {
            config.gamepad_overlay = 0;
            config.gamepad_overlay_raw = true;
            config.gamepad_overlay_raw_button = 0;
            config.gamepad_cycle = 0;
            config.gamepad_cycle_raw = true;
            config.gamepad_cycle_raw_button = 0;
            config.gamepad_expand = 0;
            config.gamepad_expand_raw = false;
            config.gamepad_expand_raw_button = 0;
            config.gamepad_session = 0;
            config.gamepad_session_raw = true;
            config.gamepad_session_raw_button = 0;
            config.gamepad_menu = 0;
            config.gamepad_menu_raw = false;
            config.gamepad_menu_raw_button = 0;
        },
                       false);

        Config::Load();
        const ConfigData loaded = Config::Read();

        EXPECT_EQ(loaded.gamepad_overlay, kLeftStickUp);
        EXPECT_FALSE(loaded.gamepad_overlay_raw);
        EXPECT_EQ(loaded.gamepad_overlay_raw_button, -1);

        EXPECT_EQ(loaded.gamepad_cycle, kRightStickRight);
        EXPECT_FALSE(loaded.gamepad_cycle_raw);
        EXPECT_EQ(loaded.gamepad_cycle_raw_button, -1);

        EXPECT_EQ(loaded.gamepad_expand, -1);
        EXPECT_TRUE(loaded.gamepad_expand_raw);
        EXPECT_EQ(loaded.gamepad_expand_raw_button, 9);

        EXPECT_EQ(loaded.gamepad_session, kLeftStickLeft);
        EXPECT_FALSE(loaded.gamepad_session_raw);
        EXPECT_EQ(loaded.gamepad_session_raw_button, -1);

        EXPECT_EQ(loaded.gamepad_menu, kRightStickUp);
        EXPECT_TRUE(loaded.gamepad_menu_raw);
        EXPECT_EQ(loaded.gamepad_menu_raw_button, 7);
    }

    TEST_F(ControllerBindingsConfigTest, PersistsClearedBindings) {
        Config::Update([](ConfigData& config) {
            config.gamepad_overlay = -1;
            config.gamepad_overlay_raw = false;
            config.gamepad_overlay_raw_button = -1;
            config.gamepad_cycle = -1;
            config.gamepad_cycle_raw = false;
            config.gamepad_cycle_raw_button = -1;
            config.gamepad_expand = -1;
            config.gamepad_expand_raw = false;
            config.gamepad_expand_raw_button = -1;
            config.gamepad_session = -1;
            config.gamepad_session_raw = false;
            config.gamepad_session_raw_button = -1;
            config.gamepad_menu = -1;
            config.gamepad_menu_raw = false;
            config.gamepad_menu_raw_button = -1;
        },
                       false);
        Config::Save();

        Config::Update([](ConfigData& config) {
            config.gamepad_overlay = 4;
            config.gamepad_cycle = 1;
            config.gamepad_expand = 2;
            config.gamepad_session = 3;
            config.gamepad_menu = 4;
        },
                       false);

        Config::Load();
        const ConfigData loaded = Config::Read();

        EXPECT_EQ(loaded.gamepad_overlay, -1);
        EXPECT_EQ(loaded.gamepad_overlay_raw_button, -1);
        EXPECT_EQ(loaded.gamepad_cycle, -1);
        EXPECT_EQ(loaded.gamepad_cycle_raw_button, -1);
        EXPECT_EQ(loaded.gamepad_expand, -1);
        EXPECT_EQ(loaded.gamepad_expand_raw_button, -1);
        EXPECT_EQ(loaded.gamepad_session, -1);
        EXPECT_EQ(loaded.gamepad_session_raw_button, -1);
        EXPECT_EQ(loaded.gamepad_menu, -1);
        EXPECT_EQ(loaded.gamepad_menu_raw_button, -1);
    }

} // namespace
