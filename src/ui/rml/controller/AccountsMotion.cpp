#include "ui/rml/controller/AccountsMotion.hpp"

#include "ui/rml/controller/TabInk.hpp"
#include "ui/rml/controller/UiMotion.hpp"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace {
    using Rml::BoxArea;

    CardExpansion::Rect Painted(Rml::Element& row) {
        CardExpansion::Rect rect;
        UiMotion::SampleBox(row, rect.offset, rect.size);
        return rect;
    }

    template <typename Visit>
    void ForEachRow(Rml::ElementDocument& document, Visit visit) {
        Rml::ElementList rows;
        document.QuerySelectorAll(rows, ".accounts-row.item");
        for (auto* row : rows)
            if (row->IsVisible(true)) visit(*row, row->GetAttribute<Rml::String>("data-id", ""));
    }
}

void AccountsMotion::Open(Rml::Element* source, const Rml::String& id) {
    auto* row = source;
    while (row && !row->IsClassSet("accounts-row"))
        row = row->GetParentNode();
    if (!row) {
        Rise("accounts-detail-modal");
        return;
    }
    if (!UiMotion::Full(row->GetContext())) {
        m_card.Hide();
        return;
    }
    const auto traveling = m_id == id ? m_card.Painted() : std::nullopt;
    m_openFrom = traveling ? *traveling : Painted(*row);
    m_card.Hide();
    m_id = id;
}

void AccountsMotion::Close(Rml::ElementDocument* document) {
    m_openFrom.reset();
    m_dialog = nullptr;
    const auto id = std::exchange(m_id, {});
    auto* modal = document ? document->GetElementById("accounts-detail-modal") : nullptr;
    auto* shell = document ? document->GetElementById("accounts-return") : nullptr;
    if (!modal || !shell || id.empty() || !UiMotion::Full(document->GetContext()) || !modal->IsVisible(true)) {
        m_card.Hide();
        return;
    }
    bool returning = false;
    ForEachRow(*document, [&](Rml::Element& row, const Rml::String& key) {
        if (key != id) return;
        const auto to = Painted(row);
        auto& body = *row.Closest(".accounts-body");
        const float top = body.GetAbsoluteOffset(BoxArea::Padding).y;
        if (to.offset.y >= top + body.GetClientHeight() || to.offset.y + to.size.y <= top) return;
        returning = m_card.Close(*modal, *shell, to);
    });
    if (returning)
        m_id = id;
    else
        m_card.Hide();
    UiMotion::Finish(*modal);
}

void AccountsMotion::Rise(const char* dialog) {
    m_card.Hide();
    m_openFrom.reset();
    m_id.clear();
    m_dialog = dialog;
}

void AccountsMotion::Sort(Rml::ElementDocument& document) {
    m_sortFrom.clear();
    if (!UiMotion::Full(document.GetContext())) return;
    // data-for reuses nodes by index. Record where each account is painted before the IDs move.
    ForEachRow(document, [&](Rml::Element& row, Rml::String id) {
        m_sortFrom.push_back({std::move(id), Painted(row).offset.y});
    });
    if (auto* table = document.QuerySelector(".accounts-table")) UiMotion::Finish(*table);
}

bool AccountsMotion::Apply(Rml::ElementDocument& document) {
    bool changed = m_card.Finished();
    if (changed && m_card.Hide()) m_id.clear();

    const auto rows = std::exchange(m_sortFrom, {});
    const auto from = std::exchange(m_openFrom, {});
    const auto* dialog = std::exchange(m_dialog, nullptr);
    if (!UiMotion::Full(document.GetContext())) return changed;

    if (!rows.empty()) {
        const float dp = document.GetContext()->GetDensityIndependentPixelRatio();
        ForEachRow(document, [&](Rml::Element& row, const Rml::String& id) {
            const auto old = std::ranges::find(rows, id, &Row::id);
            if (old == rows.end()) return;
            const float offset = old->y - row.GetAbsoluteOffset(BoxArea::Border).y;
            if (std::abs(offset) < 0.5f) return;
            UiMotion::Slide(row, 0.f, offset / dp, 0.18f);
            changed = true;
        });
    }
    if (from) {
        auto* modal = document.GetElementById("accounts-detail-modal");
        auto* shell = document.GetElementById("accounts-return");
        if (modal && shell && modal->IsVisible(true)) changed |= m_card.Open(*modal, *shell, *from);
    }
    if (dialog) {
        if (auto* modal = document.GetElementById(dialog); modal && modal->IsVisible(true)) {
            UiMotion::Fade(*modal, 0.f, 0.12f);
            UiMotion::Slide(*modal->GetFirstChild(), 0.f, 8.f, 0.14f);
            changed = true;
        }
    }
    return changed;
}
