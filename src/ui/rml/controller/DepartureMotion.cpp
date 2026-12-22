#include "ui/rml/controller/DepartureMotion.hpp"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>

#include <algorithm>

namespace {
    void Remove(const Rml::ObserverPtr<Rml::Element>& element) {
        if (element && element->GetParentNode()) element->GetParentNode()->RemoveChild(element.get());
    }
}

bool DepartureMotion::Start(Rml::Element& element) {
    auto* context = element.GetContext();
    if (!context || !context->IsThemeActive("motion")) return false;
    element.SetClass("departing", true);
    m_departing.push_back({element.GetObserverPtr(), Clock::now() + std::chrono::milliseconds(100)});
    return true;
}

bool DepartureMotion::Due() const {
    const auto now = Clock::now();
    return std::ranges::any_of(m_departing, [now](const Entry& entry) { return now >= entry.deadline; });
}

void DepartureMotion::RemoveDue() {
    const auto now = Clock::now();
    std::erase_if(m_departing, [now](const Entry& entry) {
        if (now < entry.deadline) return false;
        Remove(entry.element);
        return true;
    });
}

void DepartureMotion::Clear() {
    for (const auto& entry : m_departing)
        Remove(entry.element);
    m_departing.clear();
}
