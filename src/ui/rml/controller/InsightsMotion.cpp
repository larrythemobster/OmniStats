#include "ui/rml/controller/InsightsMotion.hpp"
#include "ui/rml/controller/TabInk.hpp"
#include "ui/rml/controller/UiMotion.hpp"

#include <RmlUi/Core/ElementDocument.h>

#include <utility>

namespace {
    using Tab = InsightsView::Tab;
    using Area = Rml::BoxArea;

    Rml::Element* VisibleBody(Rml::ElementDocument& doc) {
        auto* window = doc.QuerySelector(".view-window");
        if (!window) return nullptr;
        for (int i = 0; i < window->GetNumChildren(); ++i) {
            auto* child = window->GetChild(i);
            if (child->IsClassSet("view-body") && child->IsVisible()) return child;
        }
        return nullptr;
    }

    enum class Effect { Row,
                        Reading,
                        Recommendation,
                        Badge,
                        Bar };

    struct Reveals {
        Rml::Element& body;
        const float top = body.GetAbsoluteOffset(Area::Border).y;
        const float bottom = top + body.GetBox().GetSize(Area::Border).y;
        int remaining = 16;
        bool started = false;

        bool InView(Rml::Element& el) const {
            const float y = el.GetAbsoluteOffset(Area::Border).y;
            return y < bottom && y + el.GetBox().GetSize(Area::Border).y > top;
        }

        void Start(Rml::Element& el, Effect effect, int index) {
            --remaining;
            started = true;
            switch (effect) {
            case Effect::Row:
                UiMotion::Slide(el, 0, 10, 0.23f, index * 0.017f);
                UiMotion::Fade(el, 0.36f, 0.17f, index * 0.017f);
                break;
            case Effect::Reading:
                UiMotion::Scale(el, 0.92f, 0.92f, 0.26f, index * 0.021f);
                UiMotion::Fade(el, 0.35f, 0.2f, index * 0.021f);
                break;
            case Effect::Recommendation:
                UiMotion::Slide(el, 0, 16, 0.27f, index * 0.054f);
                UiMotion::Fade(el, 0.26f, 0.21f, index * 0.054f);
                break;
            case Effect::Badge:
                UiMotion::Scale(el, 0.82f, 0.82f, 0.29f, index * 0.04f);
                UiMotion::Fade(el, 0.38f, 0.2f, index * 0.04f);
                break;
            case Effect::Bar:
                UiMotion::Scale(el, 0.025f, 1, 0.36f, index * 0.012f);
                break;
            }
        }

        bool Rows(const char* selector) {
            auto* table = body.QuerySelector(selector);
            if (!table || !table->IsVisible(true)) return false;
            int index = 0;
            for (int i = 0; i < table->GetNumChildren() && index < 10 && remaining; ++i) {
                auto* row = table->GetChild(i);
                if (!row->IsClassSet("insights-row") || !row->IsVisible()) continue;
                if (InView(*row)) Start(*row, Effect::Row, index++);
            }
            return true;
        }

        bool Group(Rml::Element& scope, const char* selector, Effect effect, int limit) {
            Rml::ElementList items;
            scope.QuerySelectorAll(items, selector);
            int index = 0;
            bool found = false;
            for (auto* item : items) {
                if (!item->IsVisible(true)) continue;
                found = true;
                if (!remaining || index == limit) break;
                if (InView(*item)) Start(*item, effect, index++);
            }
            return found;
        }
    };
}

void InsightsMotion::Request(unsigned parts) {
    m_pending |= parts;
    m_waiting |= parts & (History | Season | Comparison | Report);
}

void InsightsMotion::Ready(Part part) {
    m_pending |= m_waiting & part;
    m_waiting &= ~part;
}

void InsightsMotion::ExpandParty(int index) {
    m_partyIndex = index;
    Request(PartyDetails);
}

void InsightsMotion::Open(Tab tab) {
    Reset();
    switch (tab) {
    case Tab::Sessions:
        Request(History);
        break;
    case Tab::People:
    case Tab::Trends:
        Request(History | Report);
        break;
    case Tab::Playstyle:
        Request(History | Comparison);
        break;
    case Tab::Season:
        Request(Season | Report);
        break;
    case Tab::Coach:
        Request(Report);
        break;
    case Tab::Recap:
        break;
    }
}

void InsightsMotion::OpenPro(std::string_view page) {
    Reset();
    if (page == "coach" || page == "challenges" || page == "roadmap" || page == "season" || page == "duo" || page == "trends")
        Request(Report);
}

void InsightsMotion::Switch(Rml::ElementDocument& doc, Tab before, Tab after) {
    if (before == after) return;
    if (!UiMotion::Full(doc.GetContext())) {
        Reset();
        return;
    }
    // Multiple clicks can arrive before the next layout. Keep the last presented source.
    const auto source = m_fromTab.value_or(before);
    auto offset = m_inkOffset, size = m_inkSize;
    if (!m_fromTab) {
        if (auto* ink = doc.QuerySelector(".travel-tabs .active .tab-ink")) {
            UiMotion::SampleBox(*ink, offset, size);
            UiMotion::Finish(*ink);
        }
        if (auto* body = VisibleBody(doc)) UiMotion::Finish(*body);
    }
    Open(after);
    if (after == source) {
        Reset();
        return;
    }
    m_fromTab = source;
    m_inkOffset = offset;
    m_inkSize = size;
}

bool InsightsMotion::Apply(ModalView<InsightsView>& insights, ModalDocument& pro, bool reportLoading) {
    if (!m_pending && !m_fromTab) return false;
    auto* doc = pro.IsVisible() ? pro.Document() : insights.IsVisible() ? insights.Document()
                                                                        : nullptr;
    if (!doc || !UiMotion::Full(doc->GetContext())) {
        Reset();
        return false;
    }
    const auto from = std::exchange(m_fromTab, std::nullopt);
    const auto parts = std::exchange(m_pending, 0u);
    auto* body = pro.IsVisible() ? doc->GetElementById("pro-body") : VisibleBody(*doc);
    if (!body) return false;
    const Tab tab = insights.model.CurrentTab();
    Reveals show{*body};
    if (from && *from != tab && !pro.IsVisible()) {
        if (m_inkSize.x > 0 && m_inkSize.y > 0) {
            if (auto* ink = doc->QuerySelector(".travel-tabs .active .tab-ink"))
                UiMotion::FromBox(*ink, m_inkOffset, m_inkSize, 0.29f);
        }
        UiMotion::Slide(*body, *from < tab ? 32.f : -32.f, 0, 0.25f);
        UiMotion::Fade(*body, 0.34f, 0.19f);
        show.started = true;
    }
    if (parts & History) {
        bool found = false;
        if (tab == Tab::Sessions) found = show.Rows(".sessions-table");
        if (tab == Tab::People) found = show.Rows(".people-table");
        if (tab == Tab::Trends) found = body->IsClassSet("weekly-breakdown") || show.Group(*body, ".trend-bar", Effect::Bar, 14);
        if (tab == Tab::Playstyle) found = show.Group(*body, ".playstyle-reading", Effect::Reading, 10);
        if (found) m_waiting &= ~History;
    }
    if ((parts & Comparison) && show.Group(*body, ".compare-block .trend-bar", Effect::Bar, 8)) m_waiting &= ~Comparison;
    if ((parts & Season) && show.Group(*body, ".season-badge", Effect::Badge, 3)) {
        show.Group(*body, ".season-progress", Effect::Bar, 8);
        m_waiting &= ~Season;
    }
    if ((parts & Report) && !reportLoading && insights.model.Pro().GetMode() != ProInsightsView::Mode::Hidden) {
        bool found = false;
        if (tab == Tab::People) {
            auto* section = pro.IsVisible() ? body : body->QuerySelector(".pro-section");
            if (section) found = show.Group(*section, ".party-item", Effect::Row, 8);
        }
        if (tab == Tab::Coach || tab == Tab::Season) {
            if (tab == Tab::Season) found = show.Group(*body, ".pro-stat", Effect::Reading, 6);
            found |= show.Group(*body, ".coach-finding", Effect::Recommendation, 5);
        }
        if (tab != Tab::People && (tab != Tab::Trends || pro.IsVisible() || body->IsClassSet("weekly-breakdown")))
            found |= show.Group(*body, ".trend-bar", Effect::Bar, 14);
        if (found) m_waiting &= ~Report;
    }
    if (parts & TrendDetails) show.Group(*body, ".trend-history .trend-bar", Effect::Bar, 14);
    if (parts & PartyDetails) {
        auto* detail = body->QuerySelector(".party-details[data-party-index='" + std::to_string(m_partyIndex) + "']");
        if (detail && detail->IsVisible(true)) {
            UiMotion::Slide(*detail, 0, -9);
            UiMotion::Fade(*detail);
            show.started = true;
            show.Group(*detail, ".trend-bar", Effect::Bar, 2);
        }
    }
    return show.started;
}
