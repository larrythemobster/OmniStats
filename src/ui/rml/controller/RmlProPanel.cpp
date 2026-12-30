#include "ui/rml/controller/RmlUiController.hpp"

#include <RmlUi/Core/ElementDocument.h>

void RmlUiController::ShowProPanel() {
    if (!m_proEntryVisible || !m_proPanel.Document() || m_proPanel.IsVisible()) return;
    m_proReturnTab = m_insights.model.CurrentTab();
    if (m_insights.IsVisible()) HideInsights(PanelExit::Switch);
    m_proPanel.Show();
    SelectProPage("overview", true);
    m_onboarding.Raise();
}

void RmlUiController::SelectProPage(const std::string& page, bool opening) {
    if (!m_proPanel.IsVisible()) return;
    using Tab = InsightsView::Tab;
    auto& model = m_insights.model;
    model.Pro().Overview().SetPage(page);
    const bool latest = opening || ((page == "overview" || page == "weekly") && model.SelectedSessionIndex() != 0);
    if (latest) {
        model.ClearArchivedSelection();
        m_insightsShowsEndedSession = false;
    }
    model.SetTab(page == "season" ? Tab::Season : page == "trends" || model.Pro().Overview().ShowsFieldReports() ? Tab::Trends
                                              : page == "duo"                                                    ? Tab::People
                                                                                                                 : Tab::Coach);
    RefreshInsights(latest || page == "weekly");
    m_insightsMotion.OpenPro(page);
    if (auto* body = m_proPanel.Document()->GetElementById("pro-body")) body->SetScrollTop(0);
    m_renderDirty = true;
}

void RmlUiController::HideProPanel(PanelExit exit) {
    m_insightsMotion.Reset();
    if (m_proEntryVisible && exit == PanelExit::Close)
        m_proPanel.Dismiss();
    else
        m_proPanel.Hide();
    m_insights.model.Pro().Overview().SetPage("");
    m_insights.model.SetTab(m_proReturnTab);
    m_insightsShowsEndedSession = false;
    m_seasonRecapSelection = 0;
    m_renderDirty = true;
}
