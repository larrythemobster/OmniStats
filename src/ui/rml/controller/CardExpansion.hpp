#pragma once

#include <RmlUi/Core/ObserverPtr.h>
#include <RmlUi/Core/Types.h>

#include <optional>

namespace Rml {
    class Element;
}

// Moves an empty card surface between a list row and the dialog it opens.
class CardExpansion {
  public:
    struct Rect {
        Rml::Vector2f offset;
        Rml::Vector2f size;
    };

    bool Open(Rml::Element& modal, Rml::Element& shell, const Rect& from);
    // The dialog itself closes at once. Only its non-interactive surface travels back.
    bool Close(Rml::Element& modal, Rml::Element& shell, const Rect& to);
    // Returns true when the hidden surface was on its way back to a row.
    bool Hide();
    bool Finished() const;
    std::optional<Rect> Painted() const;

  private:
    Rml::ObserverPtr<Rml::Element> m_surface;
    bool m_opening = false;
};
