#pragma once

#include "ui/config/DashboardLayoutConfig.hpp"
#include <RmlUi/Core/Types.h>
#include <array>
#include <optional>

class DashboardMotion {
  public:
    void OnBuild(Rml::Element* content, DashboardLayout::LayoutConfig&& layout, bool editing, bool allowed);
    void Capture(Rml::Element& content, std::optional<DashboardLayout::WidgetId> toggled = {});
    bool Pending() const {
        return m_action != Action::None || m_scrollTop > 0.f;
    }
    bool Play(Rml::Element* root, bool allowed);

  private:
    enum class Action { None,
                        Launch,
                        Edit,
                        Saved,
                        Reflow };
    Action m_action = Action::None;
    bool m_launched = false;
    float m_scrollTop = 0.f;
    std::optional<DashboardLayout::LayoutConfig> m_beforeEdit;
    std::optional<DashboardLayout::WidgetId> m_toggled;
    std::array<std::optional<Rml::Vector2f>, static_cast<size_t>(DashboardLayout::WidgetId::Tournaments) + 1> m_positions;
};
