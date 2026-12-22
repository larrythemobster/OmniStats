#pragma once

#include "ui/rml/controller/CardExpansion.hpp"

#include <optional>
#include <vector>

namespace Rml {
    class ElementDocument;
}

class AccountsMotion {
  public:
    // expands from the row containing source, else raises the dialog
    void Open(Rml::Element* source, const Rml::String& id);
    void Close(Rml::ElementDocument* document);
    void Rise(const char* dialog);
    void Sort(Rml::ElementDocument& document);
    bool Apply(Rml::ElementDocument& document);

  private:
    struct Row {
        Rml::String id;
        float y;
    };

    CardExpansion m_card;
    Rml::String m_id;
    std::optional<CardExpansion::Rect> m_openFrom;
    const char* m_dialog = nullptr;
    std::vector<Row> m_sortFrom;
};
