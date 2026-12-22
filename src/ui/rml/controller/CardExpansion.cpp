#include "ui/rml/controller/CardExpansion.hpp"

#include "ui/rml/controller/TabInk.hpp"
#include "ui/rml/controller/UiMotion.hpp"

#include <algorithm>
#include <utility>

namespace {
    using Rml::BoxArea;

    Rml::Property Travel(const CardExpansion::Rect& rect, Rml::Element& card, Rml::Vector2f size) {
        const auto delta = rect.offset - card.GetAbsoluteOffset(BoxArea::Border) + (rect.size - size) * 0.5f;
        using namespace Rml::Transforms;
        return Rml::Transform::MakeProperty({Translate2D(delta.x, delta.y), Scale2D(rect.size.x / size.x, rect.size.y / size.y)});
    }
}

bool CardExpansion::Open(Rml::Element& modal, Rml::Element& shell, const Rect& from) {
    auto& card = *modal.GetFirstChild();
    auto& surface = *shell.GetFirstChild();
    const auto size = card.GetBox().GetSize(BoxArea::Border);
    if (size.x <= 0 || size.y <= 0) return false;
    using namespace Rml::Transforms;
    const auto start = Travel(from, card, size);
    const auto end = Rml::Transform::MakeProperty({Translate2D(0.f, 0.f), Scale2D(1.f, 1.f)});
    const Rml::Property opaque(1.f, Rml::Unit::NUMBER);
    shell.RemoveProperty(Rml::PropertyId::Display);
    shell.SetProperty("background-color", "transparent");
    shell.SetProperty(Rml::PropertyId::Opacity, opaque);
    surface.SetProperty(Rml::PropertyId::Transform, start);
    surface.Animate(Rml::PropertyId::Transform, end, 0.18f, Rml::Tween::Quartic, 1, false, 0.f, &start);
    shell.Animate(Rml::PropertyId::Opacity, Rml::Property(0.f, Rml::Unit::NUMBER), 0.10f, Rml::Tween::Cubic, 1, false, 0.08f, &opaque);
    // The content fades in at full size; only the empty surface is stretched.
    UiMotion::Fade(modal, 0.f, 0.14f, 0.04f);
    m_surface = shell.GetObserverPtr();
    m_opening = true;
    return true;
}

bool CardExpansion::Close(Rml::Element& modal, Rml::Element& shell, const Rect& to) {
    // Closing mid-open sends the surface back from where it currently is.
    std::optional<Rml::Property> from;
    float shown = 0.f;
    if (m_surface && m_opening) {
        from = *m_surface->GetFirstChild()->GetProperty(Rml::PropertyId::Transform);
        shown = m_surface->GetComputedValues().opacity();
    }
    Hide();
    auto& card = *modal.GetFirstChild();
    const auto size = card.GetBox().GetSize(BoxArea::Border);
    if (size.x <= 0 || size.y <= 0) return false;
    const auto end = Travel(to, card, size);
    const auto start = from ? *from : *card.GetProperty(Rml::PropertyId::Transform);
    const Rml::Property opacity((std::max)(modal.GetComputedValues().opacity(), shown), Rml::Unit::NUMBER);
    shell.RemoveProperty(Rml::PropertyId::Display);
    shell.RemoveProperty("background-color");
    shell.SetProperty(Rml::PropertyId::Opacity, opacity);
    shell.GetFirstChild()->SetProperty(Rml::PropertyId::Transform, start);
    shell.GetFirstChild()->Animate(Rml::PropertyId::Transform, end, 0.13f, Rml::Tween::Cubic, 1, false, 0.f, &start);
    shell.Animate(Rml::PropertyId::Opacity, Rml::Property(0.f, Rml::Unit::NUMBER), 0.13f,
                  Rml::Tween(Rml::Tween::Quadratic, Rml::Tween::In), 1, false, 0.f, &opacity);
    m_surface = shell.GetObserverPtr();
    return true;
}

bool CardExpansion::Hide() {
    if (!m_surface) return false;
    m_surface->SetProperty("display", "none");
    m_surface.reset();
    return !std::exchange(m_opening, false);
}

bool CardExpansion::Finished() const {
    return m_surface && (m_surface->GetComputedValues().opacity() <= 0.f || !UiMotion::Full(m_surface->GetContext()));
}

std::optional<CardExpansion::Rect> CardExpansion::Painted() const {
    if (!m_surface) return {};
    Rect rect;
    UiMotion::SampleBox(*m_surface->GetFirstChild(), rect.offset, rect.size);
    return rect;
}
