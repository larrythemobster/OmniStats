#pragma once

#include <RmlUi/Core/ObserverPtr.h>

#include <chrono>
#include <vector>

namespace Rml {
    class Element;
}

// fades dismissed elements out, then removes them
class DepartureMotion {
  public:
    // false when motion is off and the caller must remove the element
    bool Start(Rml::Element& element);
    bool Active() const {
        return !m_departing.empty();
    }
    bool Due() const;
    void RemoveDue();
    void Clear();

  private:
    using Clock = std::chrono::steady_clock;
    struct Entry {
        Rml::ObserverPtr<Rml::Element> element;
        Clock::time_point deadline;
    };
    std::vector<Entry> m_departing;
};
