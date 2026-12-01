#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include "ui/rml/settings/SettingsPages.hpp"
#include <commdlg.h>

#include "core/config/AppVersion.hpp"
#include "utils/Storage.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "database/DatabaseManager.hpp"
#include "core/state/SessionState.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include "network/mmr/MmrService.hpp"
#include "ui/Formatting.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/backend/RmlInputWin32.hpp"
#include "ui/rml/widgets/RmlMmrGraphLines.hpp"

#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/rml/services/ShortcutBindings.hpp"

using namespace RmlUiDetail;

std::string SettingsPages::RenderShortcuts(const ConfigData& config, const std::shared_ptr<SessionState>& state, BindCaptureTarget bindCaptureTarget) {
    auto bindTarget = [](BindCaptureTarget target) { return std::to_string(static_cast<int>(target)); };
    auto bindRow = [&](const char* label, BindCaptureTarget target, const std::string& name, const char* prompt, bool canClear) {
        std::ostringstream html;
        const bool active = bindCaptureTarget == target;
        html << "<div class='setting-row'><div class='setting-info'><div class='setting-name'>" << Escape(label) << "</div></div><div class='row gap-xs'>"
             << "<button data-action='capture-bind' data-bind='" << bindTarget(target) << "'>" << (active ? prompt : Escape(name)) << "</button>";
        if (active || canClear)
            html << "<button class='ghost' data-action='" << (active ? "cancel-bind" : "clear-bind") << "' data-bind='" << bindTarget(target) << "'>" << (active ? "Cancel" : "Clear") << "</button>";
        else
            html << "<span class='bind-fixed'>Required</span>";
        html << "</div></div>";
        return html.str();
    };

    std::ostringstream out;
    out << SectionStart("Keyboard");
    for (const auto& binding : ShortcutBindings::Keyboard)
        out << bindRow(binding.label, binding.target, GetKeyDisplayName(config.*binding.key), "Press a key...", binding.canClear);
    out << SectionEnd() << SectionStart("Controller");
    for (const auto& binding : ShortcutBindings::Controller)
        out << bindRow(binding.label, binding.target, GamepadBindName(config.*binding.button, config.*binding.raw, config.*binding.rawButton), "Press a button...", true);
    out << "<div class='controller-debug'><div class='setting-help'>Controller diagnostics</div>";
    if (state && state->ui.controllerConnected.load()) {
        std::string controllerName;
        {
            std::lock_guard lock(state->ui.controllerDebugMutex);
            controllerName = state->ui.controllerDebugName;
        }
        const bool mapped = state->ui.controllerIsGameController.load();
        const int lastMapped = mapped ? state->ui.lastControllerButtonPressed.load() : -1;
        const int lastRaw = state->ui.lastRawControllerButtonPressed.load();
        out << "<div class='debug-grid'><div class='debug-row'><span class='debug-label'>Device</span><span class='debug-value'>" << Escape(controllerName.empty() ? "connected" : controllerName) << "</span></div>"
            << "<div class='debug-row'><span class='debug-label'>SDL GameController</span><span class='debug-value'>" << (mapped ? "yes" : "no · fallback joystick") << "</span></div>"
            << "<div class='debug-row'><span class='debug-label'>Overlay bind</span><span class='debug-value'>" << Escape(GamepadBindName(config.gamepad_overlay, config.gamepad_overlay_raw, config.gamepad_overlay_raw_button)) << "</span></div>"
            << "<div class='debug-row'><span class='debug-label'>Last mapped</span><span class='debug-value'>";
        if (lastMapped >= 0)
            out << Escape(GamepadBindName(lastMapped, false, -1)) << " (" << lastMapped << ")";
        else
            out << "none";
        out << "</span></div><div class='debug-row'><span class='debug-label'>Last raw</span><span class='debug-value'>" << (lastRaw >= 0 ? std::to_string(lastRaw) : "none") << "</span></div></div>";
    } else {
        out << "<div class='setting-help'>No controller detected.</div>";
    }
    out << "</div>" << SectionEnd();
    return out.str();
}
