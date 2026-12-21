#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/settings/LayoutMotion.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/rml/controller/UiMotion.hpp"

namespace {
    size_t CardIndex(Rml::Element* item) {
        const auto* key = item->IsClassSet("layout-block") ? "data-card" : "data-layout-row";
        return static_cast<size_t>(RmlUiDetail::WidgetFromDom(RmlUiDetail::Attribute(item, key)));
    }
}

LayoutMotion::Box LayoutMotion::Presented(Rml::Element& element) {
    Box box{element.GetAbsoluteOffset(Rml::BoxArea::Border), element.GetBox().GetSize(Rml::BoxArea::Border)};
    if (!box.Visible() || !element.GetTransformState()) return box;

    // Project is the inverse of the axis-aligned scale and translation currently on screen.
    auto a = box.offset, b = a + box.size;
    if (element.Project(a) && element.Project(b) && b.x > a.x && b.y > a.y) {
        const auto scale = box.size / (b - a);
        box.offset += (box.offset - a) * scale;
        box.size = box.size * scale;
    }
    return box;
}

void LayoutMotion::Capture(Rml::Element* root, Rml::Element* dragged, Rml::Vector2f displacement) {
    m_pending = false;
    if (!root || !UiMotion::Full(root->GetContext())) return;
    auto* page = root->QuerySelector(".settings-page");
    if (!page) return;
    m_cards = {};
    m_restoring = !dragged && page->QuerySelector(".layout-caption.show-hidden");
    Rml::ElementList items;
    page->QuerySelectorAll(items, ".layout-block, [data-layout-row]");
    for (auto* item : items) {
        auto& card = m_cards[CardIndex(item)];
        if (!item->IsClassSet("layout-block")) {
            card.row = Presented(*item);
            continue;
        }
        auto* face = item->GetFirstChild();
        card.face = Presented(*face);
        card.label = face->GetFirstChild()->GetInnerRML();
        card.first = face->IsClassSet("first");
        const bool moved = item == dragged || item->GetParentNode() == dragged;
        card.landed = moved || item->IsClassSet("selected");
        if (moved) {
            // Mouse-up can precede layout of the last pointer move.
            const auto size = face->GetBox().GetSize(Rml::BoxArea::Border);
            card.face.offset = face->GetAbsoluteOffset(Rml::BoxArea::Border) + displacement + (size - card.face.size) * 0.5f;
        }
    }
    m_pending = true;
}

void LayoutMotion::Play(Rml::Element* root) {
    m_pending = false;
    if (!UiMotion::Full(root->GetContext())) return;
    auto* page = root->QuerySelector(".settings-page");
    if (!page) return;
    auto* map = page->QuerySelector(".layout-map");
    Rml::ElementList items;
    page->QuerySelectorAll(items, ".layout-block, [data-layout-row]");
    for (auto* item : items) {
        auto& card = m_cards[CardIndex(item)];
        const bool block = item->IsClassSet("layout-block");
        auto& target = block ? *item->GetFirstChild() : *item;
        auto& old = block ? card.face : card.row;
        if (old.Visible()) {
            UiMotion::FromBox(target, old.offset, old.size, block ? 0.31f : 0.24f);
        } else {
            if (block && m_restoring) {
                const auto size = target.GetBox().GetSize(Rml::BoxArea::Border) * 0.35f;
                const auto start = map->GetAbsoluteOffset(Rml::BoxArea::Border) +
                                   Rml::Vector2f((map->GetOffsetWidth() - size.x) * 0.5f, map->GetOffsetHeight() - size.y);
                UiMotion::FromBox(target, start, size, 0.32f);
            } else {
                UiMotion::Scale(target, block ? 0.34f : 0.86f, block ? 0.28f : 0.72f, 0.27f);
            }
            UiMotion::Fade(target, 0.24f);
        }
        if (block && (card.landed || !old.Visible())) item->SetClass("landed", true);
        old = {};
    }
    if (map) {
        for (const auto& card : m_cards)
            if (card.face.Visible()) Shrink(*map, card);
    }
}

void LayoutMotion::Shrink(Rml::Element& map, const Card& card) {
    auto* doc = map.GetOwnerDocument();
    if (!m_departures) {
        auto layer = doc->CreateElement("div");
        layer->SetClass("layout-departures", true);
        m_departures = map.AppendChild(std::move(layer))->GetObserverPtr();
        m_departures->Animate(Rml::PropertyId::Opacity, {0.f, Rml::Unit::NUMBER}, 0.19f, {Rml::Tween::Quadratic, Rml::Tween::In});
    }
    auto face = doc->CreateElement("div");
    face->SetClass("layout-face", true);
    face->SetClass("first", card.first);
    face->SetInnerRML("<span>" + card.label + "</span>");
    const auto offset = card.face.offset - map.GetAbsoluteOffset(Rml::BoxArea::Padding);
    face->SetProperty(Rml::PropertyId::Left, {offset.x, Rml::Unit::PX});
    face->SetProperty(Rml::PropertyId::Top, {offset.y, Rml::Unit::PX});
    face->SetProperty(Rml::PropertyId::Width, {card.face.size.x, Rml::Unit::PX});
    face->SetProperty(Rml::PropertyId::Height, {card.face.size.y, Rml::Unit::PX});
    m_departures->AppendChild(std::move(face));
}

void LayoutMotion::Prune() {
    if (!m_departures) return;
    if (m_departures->GetComputedValues().opacity() > 0 && UiMotion::Full(m_departures->GetContext())) return;
    m_departures->GetParentNode()->RemoveChild(m_departures.get());
    m_departures.reset();
}
