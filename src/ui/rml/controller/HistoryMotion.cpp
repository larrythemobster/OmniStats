#include "ui/rml/controller/HistoryMotion.hpp"

#include "ui/rml/controller/TabInk.hpp"
#include "ui/rml/controller/UiMotion.hpp"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <algorithm>
#include <cmath>
#include <utility>

namespace {
    using Rml::BoxArea;

    template <typename Visit>
    void VisibleMatches(Rml::Element& table, Visit visit) {
        if (!table.IsVisible(true)) return;
        auto& list = *table.GetParentNode();
        const float top = list.GetAbsoluteOffset(BoxArea::Padding).y;
        const float bottom = top + list.GetClientHeight();
        for (int i = 0; i < table.GetNumChildren(); ++i) {
            auto* item = table.GetChild(i);
            if (!item->IsClassSet("history-match") || !item->IsVisible()) continue;
            const float y = item->GetAbsoluteOffset(BoxArea::Border).y;
            if (y >= bottom) break;
            if (y + item->GetOffsetHeight() <= top) continue;
            auto* row = item->GetLastChild();
            if (row) visit(*item, *row, row->GetAttribute<Rml::String>("data-match-id", ""));
        }
    }

    Rml::Vector2f PaintedOffset(Rml::Element& row) {
        auto& item = *row.GetParentNode();
        Rml::Vector2f offset, size;
        UiMotion::SampleBox(item, offset, size);
        return row.GetAbsoluteOffset(BoxArea::Border) + (offset - item.GetAbsoluteOffset(BoxArea::Border));
    }
}

bool HistoryMotion::RequestPage(Rml::ElementDocument* document) {
    CancelPage();
    m_waitingForPage = document && UiMotion::Full(document->GetContext());
    if (document && !m_waitingForPage) UiMotion::Finish(*document);
    return m_waitingForPage;
}

bool HistoryMotion::CancelPage() {
    m_previous.clear();
    m_reflow = false;
    return std::exchange(m_waitingForPage, false);
}

void HistoryMotion::PageReady(Rml::ElementDocument& document) {
    if (!std::exchange(m_waitingForPage, false) || !UiMotion::Full(document.GetContext())) return;
    auto* table = document.GetElementById("history-table");
    if (!table) return;
    // data-for reuses nodes by index. Snapshot the painted matches before their IDs change.
    VisibleMatches(*table, [&](Rml::Element& item, Rml::Element& row, Rml::String id) {
        m_previous.push_back({std::move(id), PaintedOffset(row).y, item.GetComputedValues().opacity()});
    });
    UiMotion::Finish(*table);
    table->GetParentNode()->SetScrollTop(0.f);
    m_reflow = true;
}

bool HistoryMotion::Reflow(Rml::ElementDocument& document) {
    const float dp = document.GetContext()->GetDensityIndependentPixelRatio();
    bool moved = false;
    float delay = 0.f;
    auto& table = *document.GetElementById("history-table");
    VisibleMatches(table, [&](Rml::Element& item, Rml::Element& row, const Rml::String& id) {
        const auto old = std::ranges::find(m_previous, id, &Row::id);
        if (old == m_previous.end()) {
            UiMotion::Slide(item, 0.f, 6.f, 0.14f, delay);
            UiMotion::Fade(item, 0.65f, 0.10f, delay);
            delay = (std::min)(delay + 0.008f, 0.032f);
            moved = true;
        } else {
            const float offset = old->y - row.GetAbsoluteOffset(BoxArea::Border).y;
            if (std::abs(offset) >= 0.5f) {
                UiMotion::Slide(item, 0.f, offset / dp, 0.16f);
                moved = true;
            }
            if (old->opacity < 1.f) {
                UiMotion::Fade(item, old->opacity, 0.13f);
                moved = true;
            }
        }
    });
    m_previous.clear();
    return moved;
}

void HistoryMotion::HideSurface() {
    if (!m_surface) return;
    m_surface->SetProperty("display", "none");
    m_surface.reset();
    if (!std::exchange(m_opening, false)) m_matchId.clear();
}

bool HistoryMotion::Expand(Rml::ElementDocument& document, const Rect& from) {
    auto* modal = document.GetElementById("history-detail-modal");
    auto* shell = document.GetElementById("history-return");
    if (!modal || !shell) return false;
    auto& card = *modal->GetFirstChild();
    auto& surface = *shell->GetFirstChild();
    const auto size = card.GetBox().GetSize(BoxArea::Border);
    if (size.x <= 0 || size.y <= 0) return false;
    const auto delta = from.offset - card.GetAbsoluteOffset(BoxArea::Border) + (from.size - size) * 0.5f;
    using namespace Rml::Transforms;
    const auto start = Rml::Transform::MakeProperty({Translate2D(delta.x, delta.y), Scale2D(from.size.x / size.x, from.size.y / size.y)});
    const auto end = Rml::Transform::MakeProperty({Translate2D(0.f, 0.f), Scale2D(1.f, 1.f)});
    const Rml::Property opaque(1.f, Rml::Unit::NUMBER);
    shell->RemoveProperty(Rml::PropertyId::Display);
    shell->SetProperty("background-color", "transparent");
    shell->SetProperty(Rml::PropertyId::Opacity, opaque);
    surface.SetProperty(Rml::PropertyId::Transform, start);
    surface.Animate(Rml::PropertyId::Transform, end, 0.18f, Rml::Tween::Quartic, 1, false, 0.f, &start);
    shell->Animate(Rml::PropertyId::Opacity, Rml::Property(0.f, Rml::Unit::NUMBER), 0.10f, Rml::Tween::Cubic, 1, false, 0.08f, &opaque);
    // The match fades in at full size; only the empty surface is stretched.
    UiMotion::Fade(*modal, 0.f, 0.14f, 0.04f);
    m_surface = shell->GetObserverPtr();
    m_opening = true;
    return true;
}

void HistoryMotion::Open(Rml::Element& target, const Rml::String& matchId) {
    if (!UiMotion::Full(target.GetContext())) {
        HideSurface();
        return;
    }
    if (target.IsClassSet("history-row")) {
        if (m_surface && m_matchId == matchId) {
            auto& from = m_openFrom.emplace();
            UiMotion::SampleBox(*m_surface->GetFirstChild(), from.offset, from.size);
        } else {
            m_openFrom = Rect{PaintedOffset(target), target.GetBox().GetSize(BoxArea::Border)};
        }
        HideSurface();
        m_matchId = matchId;
    } else if (!m_matchId.empty()) {
        m_matchId = matchId;
    }
}

void HistoryMotion::Close(Rml::ElementDocument* document) {
    // Closing mid-open sends the surface back from where it currently is.
    std::optional<Rml::Property> from;
    float shown = 0.f;
    if (m_surface && m_opening) {
        from = *m_surface->GetFirstChild()->GetProperty(Rml::PropertyId::Transform);
        shown = m_surface->GetComputedValues().opacity();
    }
    HideSurface();
    m_openFrom.reset();
    m_inkFrom.reset();
    const auto id = std::exchange(m_matchId, {});
    if (!document) {
        CancelPage();
        m_toggleFilters = false;
        return;
    }
    if (id.empty() || !UiMotion::Full(document->GetContext())) return;
    auto* modal = document->GetElementById("history-detail-modal");
    auto* shell = document->GetElementById("history-return");
    auto* table = document->GetElementById("history-table");
    if (!modal || !shell || !table || !modal->IsVisible(true)) return;
    // The real modal closes immediately. Only its non-interactive surface travels back.
    VisibleMatches(*table, [&](Rml::Element&, Rml::Element& row, const Rml::String& key) {
        if (key != id) return;
        auto* card = modal->GetFirstChild();
        const auto size = card->GetBox().GetSize(BoxArea::Border);
        if (size.x <= 0 || size.y <= 0) return;
        const auto dest = row.GetBox().GetSize(BoxArea::Border);
        const auto delta = PaintedOffset(row) - card->GetAbsoluteOffset(BoxArea::Border) + (dest - size) * 0.5f;
        const auto end = Rml::Transform::MakeProperty({Rml::Transforms::Translate2D(delta.x, delta.y),
                                                       Rml::Transforms::Scale2D(dest.x / size.x, dest.y / size.y)});
        const auto start = from ? *from : *card->GetProperty(Rml::PropertyId::Transform);
        const Rml::Property opacity((std::max)(modal->GetComputedValues().opacity(), shown), Rml::Unit::NUMBER);
        shell->RemoveProperty(Rml::PropertyId::Display);
        shell->RemoveProperty("background-color");
        shell->SetProperty(Rml::PropertyId::Opacity, opacity);
        shell->GetFirstChild()->SetProperty(Rml::PropertyId::Transform, start);
        shell->GetFirstChild()->Animate(Rml::PropertyId::Transform, end, 0.13f, Rml::Tween::Cubic, 1, false, 0.f, &start);
        shell->Animate(Rml::PropertyId::Opacity, Rml::Property(0.f, Rml::Unit::NUMBER), 0.13f,
                       Rml::Tween(Rml::Tween::Quadratic, Rml::Tween::In), 1, false, 0.f, &opacity);
        m_surface = shell->GetObserverPtr();
        m_matchId = id;
    });
    UiMotion::Finish(*modal);
}

void HistoryMotion::SwitchTab(Rml::Element& target) {
    if (!UiMotion::Full(target.GetContext())) return;
    if (auto* ink = target.GetParentNode()->QuerySelector(".active .tab-ink")) {
        auto& from = m_inkFrom.emplace();
        UiMotion::SampleBox(*ink, from.offset, from.size);
    }
}

void HistoryMotion::ToggleFilters(Rml::Element& target) {
    m_toggleFilters = UiMotion::Full(target.GetContext());
}

bool HistoryMotion::Apply(Rml::ElementDocument& document) {
    const bool finished = m_surface && (m_surface->GetComputedValues().opacity() <= 0.f || !UiMotion::Full(document.GetContext()));
    if (finished) HideSurface();
    if (!m_reflow && !m_openFrom && !m_inkFrom && !m_toggleFilters) return finished;
    const bool reflow = std::exchange(m_reflow, false);
    const bool filters = std::exchange(m_toggleFilters, false);
    const auto from = std::exchange(m_openFrom, {});
    const auto ink = std::exchange(m_inkFrom, {});
    if (!UiMotion::Full(document.GetContext())) return finished;
    bool changed = (reflow && Reflow(document)) || finished;
    if (filters) {
        float delay = 0.f;
        for (const char* id : {"history-date-filters", "history-sort-filters", "history-text-filters"}) {
            if (auto* group = document.GetElementById(id); group && group->IsVisible(true)) {
                UiMotion::Slide(*group, 0.f, -5.f, 0.13f, delay);
                delay += 0.01f;
            }
        }
        if (auto* list = document.GetElementById("history-list")) UiMotion::Slide(*list, 0.f, delay > 0.f ? -8.f : 8.f, 0.14f);
        changed = true;
    }
    if (from) changed |= Expand(document, *from);
    if (ink) {
        auto* nav = document.GetElementById("history-detail-nav");
        if (auto* active = nav->QuerySelector(".active .tab-ink")) {
            UiMotion::FromBox(*active, ink->offset, ink->size, 0.15f);
            auto& body = *document.GetElementById("history-detail-body");
            const bool forward = active->GetAbsoluteOffset(BoxArea::Border).x >= ink->offset.x;
            UiMotion::Slide(body, forward ? 8.f : -8.f, 0.f, 0.14f);
            changed = true;
        }
    }
    return changed;
}
