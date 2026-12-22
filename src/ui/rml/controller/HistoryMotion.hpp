#pragma once

#include "ui/rml/controller/CardExpansion.hpp"

#include <RmlUi/Core/Types.h>

#include <optional>
#include <vector>

namespace Rml {
    class Element;
    class ElementDocument;
}

class HistoryMotion {
  public:
    bool RequestPage(Rml::ElementDocument* document);
    bool CancelPage();
    void PageReady(Rml::ElementDocument& document);
    void Open(Rml::Element& target, const Rml::String& matchId);
    void Close(Rml::ElementDocument* document);
    void SwitchTab(Rml::Element& target);
    void ToggleFilters(Rml::Element& target);
    bool Apply(Rml::ElementDocument& document);

  private:
    using Rect = CardExpansion::Rect;
    struct Row {
        Rml::String id;
        float y;
        float opacity;
    };
    bool Reflow(Rml::ElementDocument& document);
    void HideSurface();

    bool m_waitingForPage = false;
    bool m_reflow = false;
    bool m_toggleFilters = false;
    std::vector<Row> m_previous;
    Rml::String m_matchId;
    std::optional<Rect> m_openFrom;
    std::optional<Rect> m_inkFrom;
    CardExpansion m_card;
};
