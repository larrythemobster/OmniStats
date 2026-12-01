#pragma once

#include "core/config/Config.hpp"
#include "ui/rml/services/InputCaptureService.hpp"
#include <array>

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
    };

    inline constexpr std::array Keyboard{
        KeyboardBinding{"Show overlay", BindCaptureTarget::KeyOverlay, &ConfigData::key_overlay},
        KeyboardBinding{"Cycle playlist", BindCaptureTarget::KeyCycle, &ConfigData::key_cycle},
        KeyboardBinding{"Expand live stats", BindCaptureTarget::KeyExpand, &ConfigData::key_expand},
        KeyboardBinding{"Session view", BindCaptureTarget::KeySession, &ConfigData::key_session},
        KeyboardBinding{"Graph pan older", BindCaptureTarget::KeyGraphPanLeft, &ConfigData::key_graph_pan_left},
        KeyboardBinding{"Graph pan newer", BindCaptureTarget::KeyGraphPanRight, &ConfigData::key_graph_pan_right},
        KeyboardBinding{"Session / lifetime graph", BindCaptureTarget::KeyLifetimeGraph, &ConfigData::key_lifetime_graph},
        KeyboardBinding{"Settings", BindCaptureTarget::KeyMenu, &ConfigData::key_menu, false},
        KeyboardBinding{"Save replay", BindCaptureTarget::KeySaveReplay, &ConfigData::key_save_replay},
    };

    inline constexpr std::array Controller{
        ControllerBinding{"Show overlay", BindCaptureTarget::GamepadOverlay, &ConfigData::gamepad_overlay, &ConfigData::gamepad_overlay_raw, &ConfigData::gamepad_overlay_raw_button},
        ControllerBinding{"Cycle playlist", BindCaptureTarget::GamepadCycle, &ConfigData::gamepad_cycle, &ConfigData::gamepad_cycle_raw, &ConfigData::gamepad_cycle_raw_button},
        ControllerBinding{"Expand live stats", BindCaptureTarget::GamepadExpand, &ConfigData::gamepad_expand, &ConfigData::gamepad_expand_raw, &ConfigData::gamepad_expand_raw_button},
        ControllerBinding{"Session view", BindCaptureTarget::GamepadSession, &ConfigData::gamepad_session, &ConfigData::gamepad_session_raw, &ConfigData::gamepad_session_raw_button},
        ControllerBinding{"Graph pan older", BindCaptureTarget::GamepadGraphPanLeft, &ConfigData::gamepad_graph_pan_left, &ConfigData::gamepad_graph_pan_left_raw, &ConfigData::gamepad_graph_pan_left_raw_button},
        ControllerBinding{"Graph pan newer", BindCaptureTarget::GamepadGraphPanRight, &ConfigData::gamepad_graph_pan_right, &ConfigData::gamepad_graph_pan_right_raw, &ConfigData::gamepad_graph_pan_right_raw_button},
        ControllerBinding{"Settings", BindCaptureTarget::GamepadMenu, &ConfigData::gamepad_menu, &ConfigData::gamepad_menu_raw, &ConfigData::gamepad_menu_raw_button},
    };
}
