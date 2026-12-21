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
        UiMotion::FromBox(*ink, previous.offset, previous.size, 0.26f);
}

void SettingsNavigationMotion::Arrive(Rml::Element& root, Rml::Element& page, float direction) {
    if (auto* heading = root.QuerySelector(".settings-header .settings-page-title")) {
        UiMotion::Slide(*heading, 0.f, direction == 0.f ? -10.f : direction * 12.f, 0.21f);
        UiMotion::Fade(*heading, 0.25f, 0.16f);
    }
    if (direction != 0.f) {
        UiMotion::Slide(page, 36.f * direction, 0.f, 0.27f);
        UiMotion::Fade(page, 0.24f, 0.21f);
    }
    const float bottom = page.GetAbsoluteTop() + page.GetClientHeight();
    int group = 0;
    for (int i = 0; i < page.GetNumChildren() && group < 4; ++i) {
        auto* child = page.GetChild(i);
        if (child->GetAbsoluteTop() >= bottom) break;
        if (child->GetOffsetHeight() <= 0.f || child->GetTagName() != "div") continue;
        UiMotion::Fade(*child, 0.52f, 0.19f, 0.03f * group++);
    }
}

void SettingsNavigationMotion::Retire(Rml::Element& page, float direction) {
    if (m_outgoing) m_outgoing->GetParentNode()->RemoveChild(m_outgoing.get());
    auto* stage = page.GetParentNode();
    // Non-DOM children keep their layout boxes but are excluded from reconciliation, selectors and tab order.
    stage->AppendChild(stage->RemoveChild(&page), false);
    page.SetClass("settings-retiring", true);
    const auto target = Rml::Transform::MakeProperty({Rml::Transforms::Translate2D(-24.f * direction, 0.f, Rml::Unit::DP)});
    page.Animate(Rml::PropertyId::Transform, target, 0.15f, Rml::Tween::Cubic);
    const Rml::Property opacity = *page.GetProperty(Rml::PropertyId::Opacity);
    page.SetProperty(Rml::PropertyId::Opacity, opacity);
    page.Animate(Rml::PropertyId::Opacity, Rml::Property(0.f, Rml::Unit::NUMBER), 0.15f, Rml::Tween::Quadratic);
    m_outgoing = page.GetObserverPtr();
}

void SettingsNavigationMotion::FinishRetirement() {
    // Interrupting an arrival leaves its animation-end listener in charge of restoring the inline property.
    const auto* opacity = m_outgoing->GetLocalProperty(Rml::PropertyId::Opacity);
    if (opacity && opacity->Get<float>() > 0.f && UiMotion::Full(m_outgoing->GetContext())) return;
    m_outgoing->GetParentNode()->RemoveChild(m_outgoing.get());
    m_outgoing.reset();
}
