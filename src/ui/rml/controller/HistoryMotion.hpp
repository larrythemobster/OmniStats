#pragma once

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
    struct Rect {
        Rml::Vector2f offset;
        Rml::Vector2f size;
    };
    struct Row {
        Rml::String id;
        float y;
        float opacity;
    };
    bool Reflow(Rml::ElementDocument& document);
    void HideSurface();
    bool Expand(Rml::ElementDocument& document, const Rect& from);

    bool m_waitingForPage = false;
    bool m_reflow = false;
    bool m_toggleFilters = false;
    std::vector<Row> m_previous;
    Rml::String m_matchId;
    std::optional<Rect> m_openFrom;
    std::optional<Rect> m_inkFrom;
    // The empty card surface that travels between a row and the open match.
    Rml::ObserverPtr<Rml::Element> m_surface;
    bool m_opening = false;
};
