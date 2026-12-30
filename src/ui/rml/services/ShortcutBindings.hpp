#pragma once

#include "core/config/Config.hpp"
#include "ui/rml/services/InputCaptureService.hpp"
#include <array>
#include <string_view>

namespace ShortcutBindings {
    struct KeyboardBinding {
        const char* label;
        BindCaptureTarget target;
        int ConfigData::* key;
        bool canClear = true;
    };

    struct ControllerBinding {
        const char* label;
        BindCaptureTarget target;
        int ConfigData::* button;
        bool ConfigData::* raw;
        int ConfigData::* rawButton;
        const char* profileKey;
    };

    inline constexpr std::array Keyboard{
        KeyboardBinding{"Show overlay", BindCaptureTarget::KeyOverlay, &ConfigData::key_overlay},
        KeyboardBinding{"Cycle roster playlist", BindCaptureTarget::KeyCycle, &ConfigData::key_cycle},
        KeyboardBinding{"Expand live stats", BindCaptureTarget::KeyExpand, &ConfigData::key_expand},
        KeyboardBinding{"Session view", BindCaptureTarget::KeySession, &ConfigData::key_session},
        KeyboardBinding{"Graph pan older", BindCaptureTarget::KeyGraphPanLeft, &ConfigData::key_graph_pan_left},
        KeyboardBinding{"Graph pan newer", BindCaptureTarget::KeyGraphPanRight, &ConfigData::key_graph_pan_right},
        KeyboardBinding{"Session / lifetime graph", BindCaptureTarget::KeyLifetimeGraph, &ConfigData::key_lifetime_graph},
        KeyboardBinding{"Save replay", BindCaptureTarget::KeySaveReplay, &ConfigData::key_save_replay},
        KeyboardBinding{"Settings in Rocket League", BindCaptureTarget::KeyMenu, &ConfigData::key_menu, false},
    };
    inline constexpr KeyboardBinding GlobalMenu{"Global Settings shortcut", BindCaptureTarget::KeyGlobalMenu, &ConfigData::key_menu_global};

    constexpr bool IsAlt(int vk) {
        return vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU;
    }

    constexpr bool RequiresHold(BindCaptureTarget target) {
        return target == BindCaptureTarget::GamepadCycle || target == BindCaptureTarget::GamepadExpand ||
               target == BindCaptureTarget::GamepadSession;
    }

    const char* KeyboardConflict(const ConfigData& config, BindCaptureTarget target, int key);
    BindCaptureTarget Find(const ConfigData& config, std::string_view query);
    std::string MenuHint(const ConfigData& config);

    inline constexpr std::array Controller{
        ControllerBinding{"Show overlay", BindCaptureTarget::GamepadOverlay, &ConfigData::gamepad_overlay, &ConfigData::gamepad_overlay_raw, &ConfigData::gamepad_overlay_raw_button, "overlay"},
        ControllerBinding{"Cycle roster playlist", BindCaptureTarget::GamepadCycle, &ConfigData::gamepad_cycle, &ConfigData::gamepad_cycle_raw, &ConfigData::gamepad_cycle_raw_button, "cycle"},
        ControllerBinding{"Expand live stats", BindCaptureTarget::GamepadExpand, &ConfigData::gamepad_expand, &ConfigData::gamepad_expand_raw, &ConfigData::gamepad_expand_raw_button, "expand"},
        ControllerBinding{"Session view", BindCaptureTarget::GamepadSession, &ConfigData::gamepad_session, &ConfigData::gamepad_session_raw, &ConfigData::gamepad_session_raw_button, "session"},
        ControllerBinding{"Graph pan older", BindCaptureTarget::GamepadGraphPanLeft, &ConfigData::gamepad_graph_pan_left, &ConfigData::gamepad_graph_pan_left_raw, &ConfigData::gamepad_graph_pan_left_raw_button, "pan_left"},
        ControllerBinding{"Graph pan newer", BindCaptureTarget::GamepadGraphPanRight, &ConfigData::gamepad_graph_pan_right, &ConfigData::gamepad_graph_pan_right_raw, &ConfigData::gamepad_graph_pan_right_raw_button, "pan_right"},
        ControllerBinding{"Settings", BindCaptureTarget::GamepadMenu, &ConfigData::gamepad_menu, &ConfigData::gamepad_menu_raw, &ConfigData::gamepad_menu_raw_button, "menu"},
    };
}
