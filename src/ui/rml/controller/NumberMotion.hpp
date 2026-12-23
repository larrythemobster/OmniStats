#pragma once

#include <RmlUi/Core/ObserverPtr.h>
#include <RmlUi/Core/Types.h>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Counts [data-roll] values from their old number to the new one and tints them while they change.
class NumberMotion {
  public:
    struct Change {
        const char* field;
        std::string before;
    };

    // Call after the new values reached the document.
    void Start(Rml::ElementDocument& document, const std::vector<Change>& changes);
    // True when it changed the document.
    bool Advance(Rml::Context* context);
    bool Active() const {
        return !m_rolls.empty();
    }

    struct Number {
        int value = 0;
        bool plus = false;
        bool grouped = false;
    };
    static std::optional<Number> Parse(std::string_view text);
    static std::string Format(const Number& number);
    // 1 for good news, -1 for bad, 0 when the change carries no judgement.
    static int Tone(std::string_view field, std::string_view before, std::string_view after);

  private:
    struct Roll {
        Rml::ObserverPtr<Rml::Element> element;
        std::string after, shown;
        std::optional<Number> from, to;
        double start = 0;
    };
    static void Show(Roll& roll, const std::string& text);
    static void Finish(Roll& roll);
    std::vector<Roll> m_rolls;
};
