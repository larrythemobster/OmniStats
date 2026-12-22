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
    if (m_card.Hide()) m_matchId.clear();
}

void HistoryMotion::Open(Rml::Element& target, const Rml::String& matchId) {
    if (!UiMotion::Full(target.GetContext())) {
        HideSurface();
        return;
    }
    if (target.IsClassSet("history-row")) {
        const auto traveling = m_matchId == matchId ? m_card.Painted() : std::nullopt;
        m_openFrom = traveling ? *traveling : Rect{PaintedOffset(target), target.GetBox().GetSize(BoxArea::Border)};
        HideSurface();
        m_matchId = matchId;
    } else if (!m_matchId.empty()) {
        m_matchId = matchId;
    }
}

void HistoryMotion::Close(Rml::ElementDocument* document) {
    m_openFrom.reset();
    m_inkFrom.reset();
    const auto id = std::exchange(m_matchId, {});
    if (!document) {
        m_card.Hide();
        CancelPage();
        m_toggleFilters = false;
        return;
    }
    auto* modal = document->GetElementById("history-detail-modal");
    auto* shell = document->GetElementById("history-return");
    auto* table = document->GetElementById("history-table");
    if (id.empty() || !UiMotion::Full(document->GetContext()) || !modal || !shell || !table || !modal->IsVisible(true)) {
        m_card.Hide();
        return;
    }
    bool returning = false;
    VisibleMatches(*table, [&](Rml::Element&, Rml::Element& row, const Rml::String& key) {
        if (key == id) returning = m_card.Close(*modal, *shell, {PaintedOffset(row), row.GetBox().GetSize(BoxArea::Border)});
    });
    if (returning)
        m_matchId = id;
    else
        m_card.Hide();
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
    const bool finished = m_card.Finished();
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
    if (from) {
        auto* modal = document.GetElementById("history-detail-modal");
        auto* shell = document.GetElementById("history-return");
        if (modal && shell) changed |= m_card.Open(*modal, *shell, *from);
    }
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
