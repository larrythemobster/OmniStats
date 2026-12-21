#include "ui/rml/controller/RecapMotion.hpp"

#include "ui/rml/controller/UiMotion.hpp"
#include "ui/rml/views/InsightsView.hpp"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/SystemInterface.h>

namespace {
    constexpr double CountDuration = 0.42;
    constexpr float MatchDuration = 0.22f;

    void RevealMatch(Rml::Element& details, int direction) {
        Rml::ElementList parts;
        details.QuerySelectorAll(parts, ".review-game-heading, .review-location, .review-rating, .review-table-head, .review-stat .value");
        for (auto* part : parts) {
            const bool stat = part->IsClassSet("value");
            UiMotion::Slide(*part, direction * (stat ? 13.f : 24.f), 0.f, MatchDuration);
            UiMotion::Fade(*part, stat ? 0.22f : 0.42f, 0.18f);
        }
    }

    void RevealComparison(Rml::Element& comparison) {
        UiMotion::Scale(comparison, 1.f, 0.64f, 0.25f);
        UiMotion::Fade(comparison, 0.24f, 0.17f);
        Rml::ElementList bars;
        comparison.GetElementsByClassName(bars, "recap-fill");
        for (auto* bar : bars) {
            if (bar->IsVisible(true) && bar->GetBox().GetSize().x > 0.f)
                UiMotion::Scale(*bar, 0.015f, 1.f, 0.32f, bar->IsClassSet("previous") ? 0.065f : 0.025f);
        }
    }
}

void RecapMotion::Reset(InsightsView& view) {
    view.SetRecapProgress(1.0);
    view.Review().ResetPlotMotion();
    *this = {};
}

void RecapMotion::Enter(InsightsView& view, int direction) {
    Reset(view);
    if (view.CurrentTab() != InsightsView::Tab::Recap || !view.RecapHasGames()) return;
    m_enter = m_plot = true;
    m_sessionDirection = direction;
}

void RecapMotion::Playlist() {
    m_plot = true;
    m_matchDirection = 0;
}

void RecapMotion::Match(int previous, int selected) {
    if (previous == selected || previous < 0 || selected < 0) return;
    m_matchDirection = selected > previous ? 1 : -1;
}

void RecapMotion::Compare(const InsightsView& view) {
    m_toggle = !view.CompareRows().empty();
}

void RecapMotion::BeforeUpdate(Rml::Context* context, InsightsView& view) {
    if (!m_enter && !m_countStart) return;
    if (!UiMotion::Full(context) || !view.RecapHasGames() || view.CurrentTab() != InsightsView::Tab::Recap) {
        Reset(view);
        return;
    }
    const double now = Rml::GetSystemInterface()->GetElapsedTime();
    if (m_enter) m_countStart = now;
    const double remaining = 1.0 - (now - *m_countStart) / CountDuration;
    if (remaining <= 0.0) {
        m_countStart.reset();
        view.SetRecapProgress(1.0);
    } else {
        view.SetRecapProgress(1.0 - remaining * remaining);
    }
}

bool RecapMotion::Update(Rml::ElementDocument* document, InsightsView& view) {
    if (!m_enter && !m_countStart && !m_plot && !m_toggle && !m_matchDirection && !m_matchUntil) return false;
    if (!document || !document->IsVisible() || !UiMotion::Full(document->GetContext()) || view.CurrentTab() != InsightsView::Tab::Recap) {
        Reset(view);
        return false;
    }
    if (m_countStart) document->GetContext()->RequestNextUpdate(1.0 / 60.0);
    auto& review = view.Review();
    // An entry may precede the database response. A failed or empty load consumes the request.
    const bool draw = m_plot && review.Count() > 0;
    m_plot = m_plot && !draw && review.Loading();
    if (m_matchUntil && Rml::GetSystemInterface()->GetElapsedTime() >= m_matchUntil) m_matchUntil = 0;
    const bool interrupt = m_matchUntil && (review.Previewing() || draw);
    if (!m_enter && !draw && !m_toggle && !m_matchDirection && !interrupt) return false;
    auto* card = document->GetElementById("recap-card");
    if (!card) {
        Reset(view);
        return false;
    }
    if (m_enter) {
        UiMotion::Finish(*card);
        if (m_sessionDirection) {
            UiMotion::Slide(*card, 62.f * m_sessionDirection, 0.f, 0.29f);
            UiMotion::Fade(*card, 0.42f, 0.21f);
        } else if (auto* summary = card->QuerySelector(".review-summary")) {
            UiMotion::Slide(*summary, 0.f, 13.f, 0.27f);
            UiMotion::Fade(*summary, 0.48f, 0.20f);
        }
    }
    if (m_toggle || (m_enter && view.IsComparingWithPrevious())) {
        if (auto* comparison = card->QuerySelector(".recap-compare")) {
            if (view.IsComparingWithPrevious())
                RevealComparison(*comparison);
            else
                UiMotion::Finish(*comparison);
        }
        if (!m_enter) {
            if (auto* content = card->QuerySelector(".recap-content"))
                UiMotion::Slide(*content, 0.f, view.IsComparingWithPrevious() ? -28.f : 28.f, 0.24f);
        }
    }
    if (interrupt || m_matchDirection) {
        if (auto* details = card->QuerySelector(".review-details")) {
            if (interrupt) {
                UiMotion::Finish(*details);
                m_matchUntil = 0;
            }
            if (m_matchDirection && !review.Previewing() && review.Count()) {
                RevealMatch(*details, m_matchDirection);
                m_matchUntil = Rml::GetSystemInterface()->GetElapsedTime() + MatchDuration;
            }
        }
    }
    if (draw) review.StartPlotMotion(*card);
    m_matchDirection = 0;
    m_enter = m_toggle = false;
    return true;
}
