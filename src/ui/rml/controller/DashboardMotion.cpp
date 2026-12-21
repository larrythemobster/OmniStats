#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/controller/DashboardMotion.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/rml/controller/UiMotion.hpp"
#include <utility>

namespace {
    using namespace DashboardLayout;

    bool LayoutChanged(const LayoutConfig& before, const LayoutConfig& after) {
        return before.leftColumnWeight != after.leftColumnWeight ||
               !std::ranges::equal(before.widgets, after.widgets, [](const WidgetPlacement& a, const WidgetPlacement& b) {
                   return a.id == b.id && a.zone == b.zone && a.order == b.order && a.height == b.height &&
                          a.enabled == b.enabled && a.collapsed == b.collapsed;
               });
    }

    WidgetId CardId(Rml::Element* card) {
        return RmlUiDetail::WidgetFromDom(RmlUiDetail::Attribute(card, "data-widget"));
    }

    void Saved(Rml::Element& button) {
        button.SetClass("dashboard-save", true);
        button.SetInnerRML("<span>" + button.GetInnerRML() + "</span><span class='dashboard-saved win'>Saved</span>");
        auto& label = *button.GetFirstChild();
        auto& saved = *button.GetLastChild();
        UiMotion::Fade(label, 0.f, 0.12f, 0.64f);
        UiMotion::Slide(saved, 0.f, 4.f, 0.15f);
        saved.Animate(Rml::PropertyId::Opacity, {0.f, Rml::Unit::NUMBER}, 0.11f, Rml::Tween::Cubic, 1, false, 0.54f);
    }
}

void DashboardMotion::OnBuild(Rml::Element* content, DashboardLayout::LayoutConfig&& layout, bool editing, bool allowed) {
    if (!std::exchange(m_launched, true) && allowed && !editing) m_action = Action::Launch;
    if (editing == m_beforeEdit.has_value()) return;

    if (content && allowed) {
        m_scrollTop = content->GetScrollTop();
        if (editing)
            m_action = Action::Edit;
        else
            m_action = LayoutChanged(*m_beforeEdit, layout) ? Action::Saved : Action::None;
    }
    if (editing)
        m_beforeEdit = std::move(layout);
    else
        m_beforeEdit.reset();
}

void DashboardMotion::Capture(Rml::Element& content, std::optional<DashboardLayout::WidgetId> toggled) {
    m_toggled = toggled;
    if (m_action == Action::Reflow) return;
    m_scrollTop = content.GetScrollTop();
    if (!UiMotion::Full(content.GetContext())) return;

    m_action = Action::Reflow;
    m_positions.fill(std::nullopt);
    Rml::ElementList cards;
    content.GetElementsByClassName(cards, "dashboard-widget");
    for (auto* card : cards) {
        // Project inverts the current slide, including a partially completed reorder.
        Rml::Vector2f inverse{0.f, 0.f};
        card->Project(inverse);
        m_positions[static_cast<size_t>(CardId(card))] = card->GetAbsoluteOffset(Rml::BoxArea::Border) - inverse;
    }
}

bool DashboardMotion::Play(Rml::Element* root, bool allowed) {
    const auto action = std::exchange(m_action, Action::None);
    const float scrollTop = std::exchange(m_scrollTop, 0.f);
    if (!root || !root->GetFirstChild()) return false;
    auto* content = root->GetElementById("dashboard-content");
    if (scrollTop > 0.f) content->SetScrollTop(scrollTop);
    if (!allowed || action == Action::None || !UiMotion::Full(root->GetContext())) return false;

    if (action == Action::Edit) {
        content->SetClass("dashboard-edit-reveal", true);
        return true;
    }
    if (action == Action::Saved) {
        Saved(*root->QuerySelector("[data-action='dashboard-edit']"));
        return true;
    }

    Rml::ElementList cards;
    content->GetElementsByClassName(cards, "dashboard-widget");
    if (action == Action::Launch) {
        std::ranges::sort(cards, {}, &Rml::Element::GetAbsoluteTop);
        const float bottom = content->GetAbsoluteTop() + content->GetClientHeight();
        float delay = 0.f;
        for (auto* card : cards) {
            if (card->GetAbsoluteTop() >= bottom) break;
            UiMotion::Slide(*card, 0.f, 4.f, 0.14f, delay);
            UiMotion::Fade(*card, 0.78f, 0.10f, delay);
            delay = std::min(0.032f, delay + 0.008f);
        }
        return !cards.empty();
    }

    bool moved = false;
    const float density = root->GetContext()->GetDensityIndependentPixelRatio();
    for (auto* card : cards) {
        const auto id = CardId(card);
        if (m_toggled == id && card->GetNumChildren() > 1) {
            UiMotion::Fade(*card->GetLastChild(), 0.65f, 0.11f);
            moved = true;
        }
        const auto& previous = m_positions[static_cast<size_t>(id)];
        if (!previous) continue;
        const auto delta = *previous - card->GetAbsoluteOffset(Rml::BoxArea::Border);
        if (std::abs(delta.x) < 0.5f && std::abs(delta.y) < 0.5f) continue;
        UiMotion::Slide(*card, delta.x / density, delta.y / density, 0.16f);
        moved = true;
    }
    return moved;
}
