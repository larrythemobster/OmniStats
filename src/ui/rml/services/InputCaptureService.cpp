#include "ui/rml/services/InputCaptureService.hpp"
#include <windows.h>
#include "platform/InputManager.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/services/ShortcutBindings.hpp"
#include "ui/UiState.hpp"

const char* ShortcutBindings::KeyboardConflict(const ConfigData& config, BindCaptureTarget target, int key) {
    if (key <= 0 || target == BindCaptureTarget::KeyGlobalMenu) return nullptr;
    for (const auto& other : Keyboard)
        if (other.target != target && config.*other.key == key) return other.label;
    return nullptr;
}

void InputCaptureService::BeginCapture(std::shared_ptr<UiState> state, BindCaptureTarget target) {
    if (!state) return;
    m_target = target;
    state->status->inputCaptureActive.store(true);
    state->ui.lastKeyboardKeyPressed = -1;
    state->ui.shortcutError.clear();
    state->status->lastControllerButtonPressed.store(-1);
    state->status->lastRawControllerButtonPressed.store(-1);
}

void InputCaptureService::FinishCapture(std::shared_ptr<UiState> state) {
    m_target = BindCaptureTarget::None;
    if (state) {
        state->status->inputCaptureActive.store(false);
        state->ui.shortcutError.clear();
    }
}

void InputCaptureService::ClearBind(BindCaptureTarget target) {
    if (target == BindCaptureTarget::KeyMenu) return;
    if (target == BindCaptureTarget::KeyGlobalMenu) InputManager::SetGlobalMenuKey(-1);
    Config::Update([target](ConfigData& c) {
        if (target == BindCaptureTarget::KeyGlobalMenu) c.key_menu_global = -1;
        for (const auto& binding : ShortcutBindings::Keyboard) {
            if (binding.target == target && binding.canClear) c.*binding.key = -1;
        }
        for (const auto& binding : ShortcutBindings::Controller) {
            if (binding.target != target) continue;
            c.*binding.button = -1;
            c.*binding.raw = false;
            c.*binding.rawButton = -1;
        }
    });
}

bool InputCaptureService::Update(std::shared_ptr<UiState> state) {
    if (!state || m_target == BindCaptureTarget::None) return false;
    const int vk = state->ui.lastKeyboardKeyPressed;
    if (vk == VK_ESCAPE) {
        FinishCapture(state);
        return true;
    }

    const bool controllerTarget = m_target >= BindCaptureTarget::GamepadOverlay;
    if (controllerTarget) {
        const bool mapped = state->ui.controllerIsGameController;
        const int mappedButton = state->status->lastControllerButtonPressed.load();
        const int rawButton = state->status->lastRawControllerButtonPressed.load();
        if ((mapped && mappedButton >= 0) || rawButton >= 0) {
            const auto target = m_target;
            const bool useRaw = !(mapped && mappedButton >= 0);
            const int button = useRaw ? rawButton : mappedButton;
            const auto current = Config::Read();
            for (const auto& other : ShortcutBindings::Controller) {
                if (other.target == target || current.*other.raw != useRaw ||
                    current.*(useRaw ? other.rawButton : other.button) != button) continue;
                state->status->lastControllerButtonPressed.store(-1);
                state->status->lastRawControllerButtonPressed.store(-1);
                state->ui.shortcutError = std::string("Already used for ") + other.label + ". Choose another button.";
                return true;
            }
            Config::Update([=](ConfigData& c) {
                for (const auto& binding : ShortcutBindings::Controller) {
                    if (binding.target != target) continue;
                    c.*binding.raw = useRaw;
                    c.*(useRaw ? binding.rawButton : binding.button) = button;
                    break;
                }
            });
            FinishCapture(state);
            return true;
        }
    } else if (vk > 0) {
        const auto target = m_target;
        state->ui.lastKeyboardKeyPressed = -1;
        if (target == BindCaptureTarget::KeyGlobalMenu) {
            if (vk < VK_F1 || vk > VK_F24) {
                state->ui.shortcutError = "Choose a function key. OmniStats adds Ctrl+Shift.";
                return true;
            }
            if (!InputManager::SetGlobalMenuKey(vk)) {
                state->ui.shortcutError = "Windows couldn't register Ctrl+Shift+" + GetKeyDisplayName(vk) +
                                          ". Another app may use it. Choose another key.";
                return true;
            }
            Config::Update([vk](ConfigData& c) { c.key_menu_global = vk; });
        } else {
            if (target == BindCaptureTarget::KeyOverlay && ShortcutBindings::IsAlt(vk)) {
                state->ui.shortcutError = "Alt hides the overlay. Choose another key.";
                return true;
            }
            if (const auto* other = ShortcutBindings::KeyboardConflict(Config::Read(), target, vk)) {
                state->ui.shortcutError = std::string("Already used for ") + other + ". Choose another key.";
                return true;
            }
            Config::Update([=](ConfigData& c) {
                for (const auto& binding : ShortcutBindings::Keyboard) {
                    if (binding.target == target) {
                        c.*binding.key = vk;
                        break;
                    }
                }
            });
        }
        FinishCapture(state);
        return true;
    }
    return false;
}
