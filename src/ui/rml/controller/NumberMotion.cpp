#include "ui/rml/controller/NumberMotion.hpp"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/ElementText.h>
#include <RmlUi/Core/SystemInterface.h>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <utility>

#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/rml/controller/UiMotion.hpp"

namespace {
    constexpr double kSeconds = 0.45;

    void SetText(Rml::Element& element, const std::string& text) {
        if (auto* node = dynamic_cast<Rml::ElementText*>(element.GetFirstChild())) node->SetText(text);
    }

    std::string TextOf(Rml::Element& element) {
        auto* node = dynamic_cast<Rml::ElementText*>(element.GetFirstChild());
        return node ? node->GetText() : std::string{};
    }

    std::optional<std::pair<int, int>> Record(std::string_view text) {
        const auto dash = text.find('-');
        if (dash == 0 || dash == std::string_view::npos) return std::nullopt;
        const auto wins = NumberMotion::Parse(text.substr(0, dash)), losses = NumberMotion::Parse(text.substr(dash + 1));
        if (!wins || !losses) return std::nullopt;
        return std::pair{wins->value, losses->value};
    }
}

std::optional<NumberMotion::Number> NumberMotion::Parse(std::string_view text) {
    Number number;
    if (text.starts_with('+')) {
        number.plus = true;
        text.remove_prefix(1);
    }
    std::string digits(text);
    number.grouped = std::erase(digits, ',') > 0;
    const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), number.value);
    if (digits.empty() || error != std::errc{} || end != digits.data() + digits.size()) return std::nullopt;
    return number;
}

std::string NumberMotion::Format(const Number& number) {
    const auto text = number.grouped ? RmlUiDetail::GroupThousands(number.value) : std::to_string(number.value);
    return number.plus && number.value >= 0 ? "+" + text : text;
}

int NumberMotion::Tone(std::string_view field, std::string_view before, std::string_view after) {
    if (field == "session_wins") return 1;
    if (field == "session_losses") return -1;
    if (field == "session_record") {
        const auto old = Record(before), now = Record(after);
        if (!old || !now) return 0;
        return now->first > old->first ? 1 : now->second > old->second ? -1
                                                                       : 0;
    }
    if (field != "session_mmr" && field != "session_net") return 0;
    const auto old = Parse(before), now = Parse(after);
    if (!old || !now) return 0;
    return now->value > old->value ? 1 : now->value < old->value ? -1
                                                                 : 0;
}

void NumberMotion::Show(Roll& roll, const std::string& text) {
    SetText(*roll.element.get(), text);
    roll.shown = text;
}

void NumberMotion::Finish(Roll& roll) {
    // The data binding may have written a newer value since the last frame.
    if (TextOf(*roll.element.get()) == roll.shown) Show(roll, roll.after);
    roll.element->SetClass("roll-up", false);
    roll.element->SetClass("roll-down", false);
}

void NumberMotion::Start(Rml::ElementDocument& document, const std::vector<Change>& changes) {
    const double now = Rml::GetSystemInterface()->GetElapsedTime();
    for (const auto& change : changes) {
        Rml::ElementList elements;
        document.QuerySelectorAll(elements, std::string("[data-roll='") + change.field + "']");
        for (auto* element : elements) {
            if (!element->IsVisible(true)) continue;
            std::erase_if(m_rolls, [&](Roll& roll) {
                if (roll.element.get() != element) return false;
                element->SetClass("roll-up", false);
                element->SetClass("roll-down", false);
                return true;
            });
            Roll roll{.element = element->GetObserverPtr(), .after = TextOf(*element), .from = Parse(change.before), .start = now};
            roll.shown = roll.after;
            roll.to = Parse(roll.after);
            const int tone = Tone(change.field, change.before, roll.after);
            if (tone) element->SetClass(tone > 0 ? "roll-up" : "roll-down", true);
            if (roll.from && roll.to) Show(roll, change.before);
            m_rolls.push_back(std::move(roll));
        }
    }
}

bool NumberMotion::Advance(Rml::Context* context) {
    if (m_rolls.empty()) return false;
    const double now = Rml::GetSystemInterface()->GetElapsedTime();
    const bool full = UiMotion::Full(context);
    std::erase_if(m_rolls, [&](Roll& roll) {
        const double t = (now - roll.start) / kSeconds;
        if (!roll.element) return true;
        if (!full || t >= 1.0 || TextOf(*roll.element.get()) != roll.shown) {
            Finish(roll);
            return true;
        }
        if (roll.from && roll.to) {
            const double left = 1.0 - t;
            Number shown = *roll.to;
            shown.value = roll.to->value + static_cast<int>(std::lround((roll.from->value - roll.to->value) * left * left * left));
            shown.grouped |= roll.from->grouped;
            Show(roll, Format(shown));
        }
        return false;
    });
    return true;
}
