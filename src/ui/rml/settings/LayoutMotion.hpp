#pragma once

#include "ui/config/DashboardLayoutConfig.hpp"
#include <RmlUi/Core/ObserverPtr.h>
#include <RmlUi/Core/Types.h>
#include <array>
#include <string>

namespace Rml {
    class Element;
}

class LayoutMotion {
  public:
    void Capture(Rml::Element* root, Rml::Element* dragged = nullptr, Rml::Vector2f displacement = {});
    bool Pending() const {
        return m_pending;
    }
    void Play(Rml::Element* root);
    void Prune();

  private:
    struct Box {
        Rml::Vector2f offset{};
        Rml::Vector2f size{};
        bool Visible() const {
            return size.x > 0 && size.y > 0;
        }
    };
    struct Card {
        Box face;
        Box row;
        std::string label;
        bool first = false;
        bool landed = false;
    };
    static Box Presented(Rml::Element& element);
    void Shrink(Rml::Element& map, const Card& card);

    std::array<Card, static_cast<size_t>(DashboardLayout::WidgetId::Tournaments) + 1> m_cards{};
    Rml::ObserverPtr<Rml::Element> m_departures;
    bool m_restoring = false;
    bool m_pending = false;
};
