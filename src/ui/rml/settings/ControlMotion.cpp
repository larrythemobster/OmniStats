#include "ui/rml/settings/ControlMotion.hpp"
#include "ui/rml/controller/UiMotion.hpp"

#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/SystemInterface.h>
#include <RmlUi/Core/Transform.h>

namespace {
    void Remove(Rml::ObserverPtr<Rml::Element>& observer) {
        if (observer && observer->GetParentNode()) observer->GetParentNode()->RemoveChild(observer.get());
        observer.reset();
    }
}

void ControlMotion::Fold(Rml::Element* root, const Rml::String& id) {
    Remove(m_departing);
    if (!root || !UiMotion::Full(root->GetContext())) return;
    auto* region = root->GetElementById(id);
    if (!region || !region->IsVisible(true)) return;
    auto* parent = region->GetParentNode();
    // Keep its final layout box out of the settings diff and keyboard navigation during dismissal.
    parent->AppendChild(parent->RemoveChild(region), false);
    region->SetClass("fold-closing", true);
    region->Animate(Rml::PropertyId::Transform, Rml::Transform::MakeProperty({Rml::Transforms::Translate2D(0.f, -4.f, Rml::Unit::DP)}), 0.09f, Rml::Tween::Cubic);
    region->Animate(Rml::PropertyId::Opacity, {0.f, Rml::Unit::NUMBER}, 0.09f, Rml::Tween::Quadratic);
    m_departing = region->GetObserverPtr();
}

void ControlMotion::Unfold(Rml::Element* root, const Rml::String& id) {
    Remove(m_departing);
    if (!root || !UiMotion::Full(root->GetContext())) return;
    if (auto* region = root->GetElementById(id)) {
        // Scaling an entire scrolling form shifts the hit box of the bottom controls.
        UiMotion::Slide(*region, 0.f, -4.f, 0.13f);
        UiMotion::Fade(*region, 0.65f, 0.10f);
    }
}

void ControlMotion::PreviewPalette(Rml::Element* root) {
    if (!root || !UiMotion::Full(root->GetContext())) return;
    m_palette = root->GetObserverPtr();
    m_paletteEnd = Rml::GetSystemInterface()->GetElapsedTime() + 0.27;
    root->SetClass("preview-palette", true);
}

void ControlMotion::Confirm(Rml::Element* button) {
    if (!button || !UiMotion::Full(button->GetContext())) return;
    Remove(m_badge);
    auto badge = button->GetOwnerDocument()->CreateElement("span");
    badge->SetClass("action-confirmed", true);
    badge->SetInnerRML("<span class='tick'><span class='tick-short'/><span class='tick-long'/></span>");
    m_badge = button->AppendChild(std::move(badge))->GetObserverPtr();
    m_badgeEnd = Rml::GetSystemInterface()->GetElapsedTime() + 0.88;
}

void ControlMotion::Advance() {
    if (m_departing && (!UiMotion::Full(m_departing->GetContext()) || m_departing->GetComputedValues().opacity() < 0.01f ||
                        !m_departing->GetLocalProperty(Rml::PropertyId::Opacity)))
        Remove(m_departing);
    if (!m_badge && !m_palette) return;
    const auto now = Rml::GetSystemInterface()->GetElapsedTime();
    if (m_badge) {
        if (now >= m_badgeEnd || !UiMotion::Full(m_badge->GetContext()))
            Remove(m_badge);
        else
            m_badge->GetContext()->RequestNextUpdate(m_badgeEnd - now);
    }
    if (m_palette) {
        if (now >= m_paletteEnd || !UiMotion::Full(m_palette->GetContext())) {
            m_palette->SetClass("preview-palette", false);
            m_palette.reset();
        } else
            m_palette->GetContext()->RequestNextUpdate(m_paletteEnd - now);
    }
}

void ControlMotion::ResetControls(Rml::Element* root) {
    if (!root || !UiMotion::Full(root->GetContext())) return;
    Rml::ElementList rows;
    root->QuerySelectorAll(rows, ".settings-page .setting-row");
    int n = 0;
    for (auto* row : rows) {
        if (!row->IsVisible(true)) continue;
        UiMotion::Slide(*row, 9.f, 0.f, 0.20f, 0.018f * n);
        UiMotion::Fade(*row, 0.52f, 0.16f, 0.018f * n);
        if (++n == 10) break;
    }
}

ControlMotion::Slider ControlMotion::CaptureSlider(Rml::Context* context) {
    if (!UiMotion::Full(context)) return {};
    auto* range = context->GetFocusElement();
    if (!range || !range->IsClassSet("color-range")) return {};
    for (int i = range->GetNumChildren(); i < range->GetNumChildren(true); ++i) {
        auto* bar = range->GetChild(i);
        if (bar->GetTagName() != "sliderbar") continue;
        float left = bar->GetAbsoluteLeft();
        if (const auto transform = bar->GetComputedValues().transform()) {
            for (const auto& primitive : transform->GetPrimitives())
                if (primitive.type == Rml::TransformPrimitive::TRANSLATE2D) left += primitive.translate_2d.values[0].number;
        }
        return {bar->GetObserverPtr(), left};
    }
    return {};
}

void ControlMotion::Slider::Play() const {
    if (bar && left != bar->GetAbsoluteLeft())
        UiMotion::Slide(*bar.get(), (left - bar->GetAbsoluteLeft()) / bar->GetContext()->GetDensityIndependentPixelRatio(), 0.f, 0.10f);
}
