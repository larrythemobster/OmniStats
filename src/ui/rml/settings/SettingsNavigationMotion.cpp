#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/settings/SettingsNavigationMotion.hpp"
#include "ui/rml/controller/UiMotion.hpp"
#include <RmlUi/Core/Transform.h>

SettingsNavigationMotion::RailBox SettingsNavigationMotion::CaptureRail(Rml::Element& root) {
    auto* ink = root.QuerySelector(".settings-rail-ink");
    if (!ink) return {};
    RailBox box{ink->GetAbsoluteOffset(Rml::BoxArea::Border), ink->GetBox().GetSize(Rml::BoxArea::Border)};
    // Layout offsets exclude transforms. A second click starts at the currently painted box.
    const auto layoutSize = box.size;
    if (const auto transform = ink->GetProperty<Rml::TransformPtr>("transform")) {
        for (const auto& primitive : transform->GetPrimitives()) {
            if (primitive.type == Rml::TransformPrimitive::TRANSLATE2D) {
                box.offset.x += primitive.translate_2d.values[0].number;
                box.offset.y += primitive.translate_2d.values[1].number;
            } else if (primitive.type == Rml::TransformPrimitive::SCALE2D) {
                box.size.x *= primitive.scale_2d.values[0];
                box.size.y *= primitive.scale_2d.values[1];
            }
        }
    }
    box.offset += (layoutSize - box.size) * 0.5f;
    return box;
}

void SettingsNavigationMotion::MoveRail(Rml::Element& root, RailBox previous) {
    if (previous.size.y <= 0.f) return;
    if (auto* ink = root.QuerySelector(".settings-rail-ink"))
        UiMotion::FromBox(*ink, previous.offset, previous.size, 0.16f);
}
