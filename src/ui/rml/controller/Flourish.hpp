#pragma once

#include <RmlUi/Core/Types.h>
#include <string_view>

// Rare animations played after a match. They draw in a stage above the page, so page updates cannot cut them off.
namespace Flourish {
    enum class Kind { None,
                      Bounce,
                      Launch };

    struct Match {
        std::string_view guid;
        int crossbarsSelf = 0;
        bool won = false;
        bool dashboard = false;
    };

    // The match id is the dice, so the same match always gives the same answer.
    Kind Pick(const Match& match, std::string_view today, std::string_view lastDay);

    // Both need a finished layout and return the seconds until Clear may run.
    float Bounce(Rml::Element& layer, Rml::Element& card, bool arriving);
    float Launch(Rml::Element& layer, Rml::Element& logo);
    void Clear(Rml::Element& layer);

    // The visible dashboard card with the most room for the ball to fall and bounce.
    Rml::Element* LandingCard(Rml::Element& shell);
}
