#pragma once

#include <optional>

namespace Rml {
    class Context;
    class ElementDocument;
}
class InsightsView;

class RecapMotion {
  public:
    void Enter(InsightsView& view, int direction = 0);
    void Match(int previous, int selected);
    void Playlist();
    void Compare(const InsightsView& view);
    void Reset(InsightsView& view);

    void BeforeUpdate(Rml::Context* context, InsightsView& view);
    bool Update(Rml::ElementDocument* document, InsightsView& view);

  private:
    std::optional<double> m_countStart;
    double m_matchUntil = 0;
    int m_sessionDirection = 0, m_matchDirection = 0;
    bool m_enter = false, m_plot = false, m_toggle = false;
};
