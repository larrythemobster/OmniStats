#include "ui/rml/services/InputCaptureService.hpp"
#include <windows.h>
#include "ui/rml/services/ShortcutBindings.hpp"
#include "core/state/SessionState.hpp"

void InputCaptureService::BeginCapture(std::shared_ptr<SessionState> state, BindCaptureTarget target) {
    if (!state) return;
    m_target = target;
    state->ui.inputCaptureActive.store(true);
    state->ui.lastKeyboardKeyPressed.store(-1);
    state->ui.lastControllerButtonPressed.store(-1);
    state->ui.lastRawControllerButtonPressed.store(-1);
}

void InputCaptureService::FinishCapture(std::shared_ptr<SessionState> state) {
    m_target = BindCaptureTarget::None;
    if (state) state->ui.inputCaptureActive.store(false);
}

void InputCaptureService::ClearBind(BindCaptureTarget target) {
    if (target == BindCaptureTarget::KeyMenu) return;
    Config::Update([target](ConfigData& c) {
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

bool InputCaptureService::Update(std::shared_ptr<SessionState> state) {
    if (!state || m_target == BindCaptureTarget::None) return false;
    const int vk = state->ui.lastKeyboardKeyPressed.load();
    if (vk == VK_ESCAPE) {
        FinishCapture(state);
        return true;
    }

    const bool controllerTarget = m_target >= BindCaptureTarget::GamepadOverlay;
    if (controllerTarget) {
        const bool mapped = state->ui.controllerIsGameController.load();
        const int mappedButton = state->ui.lastControllerButtonPressed.load();
        const int rawButton = state->ui.lastRawControllerButtonPressed.load();
        if ((mapped && mappedButton >= 0) || rawButton >= 0) {
            const auto target = m_target;
            Config::Update([=](ConfigData& c) {
                const bool useRaw = !(mapped && mappedButton >= 0);
                const int button = useRaw ? rawButton : mappedButton;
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
        Config::Update([=](ConfigData& c) {
            for (const auto& binding : ShortcutBindings::Keyboard) {
                if (binding.target == target) {
                    c.*binding.key = vk;
                    break;
                }
            }
        });
        FinishCapture(state);
        return true;
    }
    return false;
}
