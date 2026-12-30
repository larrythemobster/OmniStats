#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include "ui/rml/settings/SettingsPages.hpp"
#include "ui/UiState.hpp"
#include "ui/window/KeyNames.hpp"
#include <algorithm>
#include <sstream>

#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/rml/services/ShortcutBindings.hpp"

using namespace RmlUiDetail;

namespace {
    std::string KeyName(int key) {
        if (key >= VK_F13 && key <= VK_F24) return "F" + std::to_string(key - VK_F1 + 1);
        return key > 0 ? GetKeyDisplayName(key) : "None";
    }

    std::string GlobalName(int key) {
        return key > 0 ? "Ctrl+Shift+" + KeyName(key) : "Off";
    }

    const char* ShortcutLabel(const ConfigData& config, BindCaptureTarget target, const char* label) {
        if (config.graph_follow_current_playlist &&
            (target == BindCaptureTarget::KeyCycle || target == BindCaptureTarget::GamepadCycle))
            return "Cycle roster and graph playlists";
        return label;
    }

    std::string ControllerName(const ConfigData& config, const ShortcutBindings::ControllerBinding& binding) {
        return GamepadBindName(config.*binding.button, config.*binding.raw, config.*binding.rawButton);
    }
}

std::string ShortcutBindings::MenuHint(const ConfigData& config) {
    std::string hint = KeyName(config.key_menu) + " in Rocket League";
    if (config.key_menu_global > 0) hint += " or " + GlobalName(config.key_menu_global) + " anywhere";
    return hint;
}

BindCaptureTarget ShortcutBindings::Find(const ConfigData& config, std::string_view query) {
    auto term = ToLower(std::string(query));
    const bool controller = term.starts_with("controller ") || term.starts_with("gamepad ");
    const bool keyboard = term.starts_with("keyboard ");
    if (controller || keyboard) term.erase(0, term.find(' ') + 1);
    if (term.starts_with("hold ")) term.erase(0, 5);
    if (term.empty()) return BindCaptureTarget::None;
    const auto labelMatch = [&](const char* label) {
        return term.size() >= 3 && ToLower(label).find(term) != std::string::npos;
    };
    if (!controller) {
        for (const auto& binding : Keyboard) {
            const int key = config.*binding.key;
            if (key > 0 && ToLower(KeyName(key)) == term) return binding.target;
        }
        if (term == "settings" || term == "menu") return BindCaptureTarget::KeyMenu;
        if (labelMatch(GlobalMenu.label) || (config.key_menu_global > 0 &&
                                             (term == ToLower(GlobalName(config.key_menu_global)) || term == ToLower(KeyName(config.key_menu_global)))))
            return GlobalMenu.target;
        for (const auto& binding : Keyboard)
            if (labelMatch(ShortcutLabel(config, binding.target, binding.label)) ||
                (binding.target == BindCaptureTarget::KeyCycle && term == "cycle playlist"))
                return binding.target;
    }
    if (keyboard) return BindCaptureTarget::None;
    const auto hold = ToLower(ControllerName(config, Controller.front()));
    for (const auto& binding : Controller) {
        const auto name = ToLower(ControllerName(config, binding));
        if (labelMatch(ShortcutLabel(config, binding.target, binding.label)) || (name != "none" && (name == term ||
                                                                                                    (RequiresHold(binding.target) && hold != "none" && term == hold + " + " + name)))) return binding.target;
    }
    return BindCaptureTarget::None;
}

std::string SettingsPages::RenderShortcuts(const ConfigData& config, const std::shared_ptr<UiState>& state, BindCaptureTarget bindCaptureTarget, bool showController) {
    auto bindTarget = [](BindCaptureTarget target) { return std::to_string(static_cast<int>(target)); };
    auto bindRow = [&](const char* label, BindCaptureTarget target, const std::string& name, const char* prompt, bool canClear,
                       const std::string& help, const std::string& warning = {}) {
        std::ostringstream html;
        const bool active = bindCaptureTarget == target;
        html << "<div class='setting-row'><div class='setting-info'><div class='setting-name'>" << Escape(label) << "</div>";
        if (!help.empty()) html << "<div class='setting-help'>" << Escape(help) << "</div>";
        const auto& error = active && state && !state->ui.shortcutError.empty() ? state->ui.shortcutError : warning;
        if (!error.empty()) html << "<div class='setting-help loss'>" << Escape(error) << "</div>";
        html << "</div><div class='row gap-xs'>"
             << "<button data-action='capture-bind' data-bind='" << bindTarget(target) << "'>" << (active ? prompt : Escape(name)) << "</button>";
        if (active) {
            if (canClear)
                html << "<button class='ghost' data-action='clear-bind' data-bind='" << bindTarget(target) << "'>Clear</button>";
            html << "<button class='ghost' data-action='cancel-bind'>Cancel</button>";
        }
        html << "</div></div>";
        return html.str();
    };

    std::ostringstream out;
    out << "<div class='setting-help section-help'>Select a shortcut to change it. Esc cancels. You can always open Settings from the OmniStats tray icon.</div>"
        << SectionStart("Keyboard");
    for (const auto& binding : ShortcutBindings::Keyboard) {
        const int key = config.*binding.key;
        std::string help;
        std::string warning;
        if (binding.target == BindCaptureTarget::KeySaveReplay)
            help = "The key OmniStats presses to save a replay. Match the binding in Rocket League.";
        if (binding.target == BindCaptureTarget::KeyOverlay) {
            help = "Hold to show the overlay.";
            if (ShortcutBindings::IsAlt(key)) warning = "Alt hides the overlay. Choose another key.";
        }
        if (const auto* other = ShortcutBindings::KeyboardConflict(config, binding.target, key))
            warning = std::string("Also assigned to ") + other + ". Choose a different key.";
        if (key == VK_F8) {
            if (!help.empty()) help += " ";
            help += "Medal also uses F8 for clips by default. Change one shortcut if you use both.";
        }
        out << bindRow(ShortcutLabel(config, binding.target, binding.label), binding.target, KeyName(key), "Press a key...", binding.canClear, help, warning);
    }
    out << bindRow(ShortcutBindings::GlobalMenu.label, BindCaptureTarget::KeyGlobalMenu, GlobalName(config.key_menu_global),
                   "Press F1-F24...", true, "Optional. Adds Ctrl+Shift to your function key and works in other apps.",
                   state && state->ui.globalShortcutUnavailable ? "Windows couldn't register this shortcut. Choose another key or clear it." : "");
    out << SectionEnd() << "<div id='controller-bindings'>" << SectionStart("Controller");
    const bool connected = state && state->ui.controllerConnected;
    if (state && (!state->ui.controllerDevices.empty() || !config.gamepad_device.empty())) {
        std::vector<SelectOption> devices{{"", "Automatic"}};
        for (const auto& device : state->ui.controllerDevices)
            devices.push_back({device.id, device.name + (device.mapped ? "" : " (joystick)")});
        if (std::none_of(devices.begin(), devices.end(), [&](const auto& option) { return option.value == config.gamepad_device; }))
            devices.push_back({config.gamepad_device, "Selected device offline"});
        out << SelectRow("gamepad_device", "Input device", "Automatic prefers a mapped controller. Each device keeps its own shortcuts.",
                         devices, config.gamepad_device);
    }
    if (!connected) {
        const bool editing = bindCaptureTarget >= BindCaptureTarget::GamepadOverlay;
        if (!editing)
            out << ActionRow("No controller connected", "Connect a controller or review your saved bindings.",
                             Button("settings-group:controller", showController ? "Hide bindings" : "Show bindings", "ghost"));
        if (!showController && !editing) {
            out << SectionEnd() << "</div>";
            return out.str();
        }
    }
    out << "<div class='fold-options' id='options-controller'>";
    const auto hold = ControllerName(config, ShortcutBindings::Controller.front());
    if (hold == "None")
        out << "<div class='setting-help loss'>Bind Show overlay to use the controller shortcuts for playlists, live stats and Session.</div>";
    for (const auto& binding : ShortcutBindings::Controller) {
        const auto name = ControllerName(config, binding);
        std::string help;
        if (binding.target == BindCaptureTarget::GamepadOverlay) help = "Hold to show the overlay.";
        if (ShortcutBindings::RequiresHold(binding.target) && hold != "None")
            help = "Hold " + hold + (name == "None" ? " + a button you choose" : " + " + name);
        out << bindRow(ShortcutLabel(config, binding.target, binding.label), binding.target, name, "Press a button...", true, help);
    }
    out << "</div>";
    if (connected) {
        out << "<div class='controller-debug'><div class='setting-help'>Controller diagnostics</div>";
        const auto& controllerName = state->ui.controllerDebugName;
        const bool mapped = state->ui.controllerIsGameController;
        const int lastMapped = mapped ? state->status->lastControllerButtonPressed.load() : -1;
        const int lastRaw = state->status->lastRawControllerButtonPressed.load();
        out << "<div class='debug-grid'><div class='debug-row'><span class='debug-label'>Device</span><span class='debug-value'>" << Escape(controllerName.empty() ? "connected" : controllerName) << "</span></div>"
            << "<div class='debug-row'><span class='debug-label'>SDL GameController</span><span class='debug-value'>" << (mapped ? "yes" : "no · fallback joystick") << "</span></div>"
            << "<div class='debug-row'><span class='debug-label'>Overlay bind</span><span class='debug-value'>" << Escape(GamepadBindName(config.gamepad_overlay, config.gamepad_overlay_raw, config.gamepad_overlay_raw_button)) << "</span></div>"
            << "<div class='debug-row'><span class='debug-label'>Last mapped</span><span class='debug-value'>";
        if (lastMapped >= 0)
            out << Escape(GamepadBindName(lastMapped, false, -1)) << " (" << lastMapped << ")";
        else
            out << "none";
        out << "</span></div><div class='debug-row'><span class='debug-label'>Last raw</span><span class='debug-value'>" << (lastRaw >= 0 ? std::to_string(lastRaw) : "none") << "</span></div></div>";
        out << "</div>";
    }
    out << SectionEnd() << "</div>";
    return out.str();
}
