#pragma once

#include "ui/rml/controller/ModalDocument.hpp"
#include "ui/rml/views/InsightsView.hpp"

#include <optional>
#include <string_view>

class InsightsMotion {
  public:
    using Tab = InsightsView::Tab;
    enum Part : unsigned { History = 1,
                           Report = 2,
                           Comparison = 4,
                           Season = 8,
                           TrendDetails = 16,
                           PartyDetails = 32 };

    void Reset() {
        *this = {};
    }
    void Open(Tab tab);
    void OpenPro(std::string_view page);
    void Switch(Rml::ElementDocument& doc, Tab before, Tab after);
    void Request(unsigned parts);
    void Ready(Part part);
    void ExpandParty(int index);
    bool Apply(ModalView<InsightsView>& insights, ModalDocument& pro, bool reportLoading);

  private:
    std::optional<Tab> m_fromTab;
    Rml::Vector2f m_inkOffset{0.f, 0.f}, m_inkSize{0.f, 0.f};
    unsigned m_pending = 0, m_waiting = 0;
    int m_partyIndex = -1;
};
