#pragma once

#include <RmlUi/Core/Types.h>

namespace SettingsNavigationMotion {
    struct RailBox {
        Rml::Vector2f offset{0.f, 0.f};
        Rml::Vector2f size{0.f, 0.f};
    };

    RailBox CaptureRail(Rml::Element& root);
    void MoveRail(Rml::Element& root, RailBox previous);
}
