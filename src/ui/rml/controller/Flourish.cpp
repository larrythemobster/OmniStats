#include "ui/rml/controller/Flourish.hpp"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Transform.h>
#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>

#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/rml/controller/UiMotion.hpp"

namespace Flourish {
    namespace {
        using Rml::PropertyId;
        using Rml::Tween;
        using UiMotion::Sequence;

        constexpr int kMinCrossbars = 2;
        constexpr uint64_t kBounceOdds = 12;
        constexpr uint64_t kLaunchOdds = 100;
        constexpr float kJump = 0.001f;
        const Tween kLinear(Tween::Linear);
        const Tween kFalling(Tween::Quadratic, Tween::In);
        const Tween kRising(Tween::Quadratic, Tween::Out);
        const Tween kSettling(Tween::Sine, Tween::InOut);

        uint64_t Roll(std::string_view guid, std::string_view salt) {
            uint64_t hash = RmlUiDetail::kFnvOffset;
            RmlUiDetail::HashAppend(hash, salt);
            RmlUiDetail::HashAppend(hash, guid);
            return RmlUiDetail::AvalancheHash(hash);
        }

        float Density(const Rml::Element& element) {
            return element.GetContext()->GetDensityIndependentPixelRatio();
        }

        Rml::Property Move(float xPx, float yPx, float degrees = 0.f) {
            return Rml::Transform::MakeProperty({Rml::Transforms::Translate2D(xPx, yPx), Rml::Transforms::Rotate2D(degrees)});
        }

        Rml::Property Size(float scale) {
            return Rml::Transform::MakeProperty({Rml::Transforms::Scale2D(scale, scale)});
        }

        Rml::Property Opacity(float value) {
            return Rml::Property(value, Rml::Unit::NUMBER);
        }

        Rml::Element* Add(Rml::Element& parent, const char* classes) {
            auto* child = parent.AppendChild(parent.GetOwnerDocument()->CreateElement("div"));
            child->SetClassNames(classes);
            return child;
        }

        Rml::Element& Stage(Rml::Element& layer, Rml::Element& over) {
            Clear(layer);
            const auto offset = over.GetAbsoluteOffset(Rml::BoxArea::Border) - layer.GetAbsoluteOffset(Rml::BoxArea::Padding);
            const auto size = over.GetBox().GetSize(Rml::BoxArea::Border);
            auto* stage = Add(layer, "flourish");
            stage->SetProperty(PropertyId::Left, Rml::Property(offset.x, Rml::Unit::PX));
            stage->SetProperty(PropertyId::Top, Rml::Property(offset.y, Rml::Unit::PX));
            stage->SetProperty(PropertyId::Width, Rml::Property(size.x, Rml::Unit::PX));
            stage->SetProperty(PropertyId::Height, Rml::Property(size.y, Rml::Unit::PX));
            return *stage;
        }
    }

    Kind Pick(const Match& match, std::string_view today, std::string_view lastDay) {
        if (match.guid.empty() || today == lastDay) return Kind::None;
        if (match.crossbarsSelf >= kMinCrossbars && Roll(match.guid, "bounce") % kBounceOdds == 0) return Kind::Bounce;
        if (match.dashboard && match.won && Roll(match.guid, "launch") % kLaunchOdds == 0) return Kind::Launch;
        return Kind::None;
    }

    void Clear(Rml::Element& layer) {
        if (auto* stage = layer.QuerySelector(".flourish")) stage->GetParentNode()->RemoveChild(stage);
    }

    Rml::Element* LandingCard(Rml::Element& shell) {
        auto* content = shell.QuerySelector(".dashboard-content");
        const float dp = Density(shell);
        const float top = content->GetAbsoluteTop();
        const float bottom = top + content->GetClientHeight();
        const float ideal = shell.GetAbsoluteTop() + shell.GetClientHeight() * 0.45f;
        Rml::ElementList cards;
        shell.GetElementsByClassName(cards, "dashboard-widget");
        Rml::Element* best = nullptr;
        float bestCost = std::numeric_limits<float>::max();
        for (auto* card : cards) {
            const float cardTop = card->GetAbsoluteTop();
            if (!card->IsVisible(true) || cardTop < top || cardTop + 24.f * dp > bottom) continue;
            // The ball leaves to the left, so a card at the window edge hides most of its exit.
            const bool cramped = card->GetAbsoluteLeft() - shell.GetAbsoluteLeft() < 120.f * dp;
            const float cost = std::abs(cardTop - ideal) + (cramped ? 150.f * dp : 0.f);
            if (cost >= bestCost) continue;
            best = card;
            bestCost = cost;
        }
        return best;
    }

    float Bounce(Rml::Element& layer, Rml::Element& card, bool arriving) {
        constexpr float kArrive = 0.16f;
        constexpr float kDelay = 0.45f;
        // One gravity (4000dp/s2) for all three arcs: 260dp down, 70dp up, 330dp down.
        constexpr float kDrop = 0.36f;
        constexpr float kRise = 0.187f;
        constexpr float kFall = 0.406f;
        constexpr float kFlight = kDrop + kRise + kFall;
        constexpr float kFade = 0.12f;
        const float dp = Density(card);
        const float speed = -300.f * dp;

        auto& stage = Stage(layer, card);
        auto* bar = Add(stage, "flourish-bar");
        auto* flash = Add(*bar, "flourish-flash");
        Sequence(*flash, PropertyId::Opacity, Opacity(0.f), {{Opacity(1.f), 0.02f, kLinear}, {Opacity(0.f), 0.35f, kRising}}, kDelay + kDrop);

        auto* ball = Add(stage, "flourish-ball");
        ball->SetInnerRML("<div><img src='res://images/ball.png'/></div>");
        Sequence(*ball, PropertyId::Transform, Move(-speed * kDrop, 0.f), {{Move(speed * (kRise + kFall), 0.f), kFlight, kLinear}}, kDelay);
        Sequence(*ball, PropertyId::Opacity, Opacity(0.f),
                 {{Opacity(1.f), 0.06f, kLinear}, {Opacity(1.f), kFlight - 0.06f - kFade, kLinear}, {Opacity(0.f), kFade, kLinear}}, kDelay);
        auto* height = ball->GetFirstChild();
        Sequence(*height, PropertyId::Transform, Move(0.f, -260.f * dp),
                 {{Move(0.f, 0.f), kDrop, kFalling}, {Move(0.f, -70.f * dp), kRise, kRising}, {Move(0.f, 260.f * dp), kFall, kFalling}}, kDelay);
        Sequence(*height->GetFirstChild(), PropertyId::Transform, Move(0.f, 0.f, 60.f),
                 {{Move(0.f, 0.f), kDrop, kLinear}, {Move(0.f, 0.f, -420.f), kRise + kFall, kLinear}}, kDelay);

        // The ball lands left of centre, so that end dips first. Wide cards tilt less to move their corners as far.
        const float tilt = std::min(1.f, 420.f * dp / card.GetBox().GetSize(Rml::BoxArea::Border).x);
        for (auto* element : {&card, bar}) {
            Sequence(*element, PropertyId::Transform, Move(0.f, arriving ? 6.f * dp : 0.f),
                     {{Move(0.f, 0.f), kArrive, Tween(Tween::Cubic, Tween::Out)},
                      {Move(0.f, 0.f), kDelay + kDrop - kArrive, kLinear},
                      {Move(0.f, 6.f * dp, -1.4f * tilt), 0.05f, Tween(Tween::Cubic, Tween::Out)},
                      {Move(0.f, -2.f * dp, 0.6f * tilt), 0.11f, kSettling},
                      {Move(0.f, 0.f), 0.16f, kSettling}});
        }
        if (arriving) UiMotion::Fade(card, 0.f, kArrive);
        return kDelay + kFlight + 0.1f;
    }

    float Launch(Rml::Element& layer, Rml::Element& logo) {
        constexpr float kCharge = 0.42f;
        constexpr float kFlight = 0.60f;
        constexpr float kGap = 0.35f;
        constexpr float kReturn = kCharge + kFlight + kGap;
        // Turns the flame's tip to face right.
        constexpr float kHeading = 62.f;
        const float dp = Density(logo);
        const float width = logo.GetBox().GetSize(Rml::BoxArea::Border).x;
        const float distance = layer.GetAbsoluteLeft() + layer.GetClientWidth() - logo.GetAbsoluteLeft() + 90.f * dp;

        Sequence(logo, PropertyId::Transform, Move(0.f, 0.f),
                 {{Move(-1.f * dp, 1.f * dp, 12.f), 0.06f, kLinear},
                  {Move(-1.f * dp, -1.f * dp, 24.f), 0.06f, kLinear},
                  {Move(-3.f * dp, 1.f * dp, 38.f), 0.06f, kLinear},
                  {Move(-2.f * dp, -1.f * dp, 50.f), 0.06f, kLinear},
                  {Move(-5.f * dp, 1.f * dp, 58.f), 0.06f, kLinear},
                  {Move(-4.f * dp, -1.f * dp, kHeading), 0.06f, kLinear},
                  {Move(-5.f * dp, 0.f, kHeading), kCharge - 0.36f, kLinear},
                  {Move(0.f, -36.f * dp), kJump, kLinear},
                  {Move(0.f, -36.f * dp), kFlight + kGap - kJump, kLinear},
                  {Move(0.f, 0.f), 0.18f, kFalling},
                  {Move(0.f, -7.f * dp), 0.09f, kRising},
                  {Move(0.f, 0.f), 0.09f, kFalling}});
        Sequence(logo, PropertyId::Opacity, Opacity(1.f),
                 {{Opacity(1.f), kCharge - kJump, kLinear},
                  {Opacity(0.f), kJump, kLinear},
                  {Opacity(0.f), kFlight + kGap - kJump, kLinear},
                  {Opacity(1.f), kJump, kLinear}});

        auto& stage = Stage(layer, logo);
        // The rocket's position is the cube of time, so each puff appears as it passes.
        constexpr int kPuffs = 64;
        constexpr float kScatter[] = {0.f, -2.5f, 1.5f, 3.f, -1.f};
        for (int i = 0; i < kPuffs; ++i) {
            const float along = static_cast<float>(i) / kPuffs;
            const float at = kCharge + kFlight * std::cbrt(along);
            auto* puff = Add(stage, i % 3 == 0 ? "flourish-puff bright" : "flourish-puff");
            puff->SetProperty(PropertyId::Left, Rml::Property(along * distance - width * 0.6f, Rml::Unit::PX));
            puff->SetProperty(PropertyId::Top, Rml::Property(6.f + kScatter[i % std::size(kScatter)], Rml::Unit::DP));
            Sequence(*puff, PropertyId::Opacity, Opacity(0.f), {{Opacity(0.6f), 0.02f, kLinear}, {Opacity(0.f), 0.30f, kLinear}}, at);
            Sequence(*puff, PropertyId::Transform, Size(1.f), {{Size(0.25f), 0.32f, kLinear}}, at);
        }

        auto* rocket = Add(stage, "flourish-rocket");
        rocket->SetInnerRML("<div class='flourish-flame tip'></div><div class='flourish-flame tail'></div><div class='flourish-flame'></div>"
                            "<div class='flourish-flame core'></div><img src='res://images/Logo.png'/>");
        rocket->GetLastChild()->SetProperty(PropertyId::Transform, Move(0.f, 0.f, kHeading));
        Sequence(*rocket, PropertyId::Transform, Move(-5.f * dp, 0.f), {{Move(distance, 0.f), kFlight, Tween(Tween::Cubic, Tween::In)}}, kCharge);
        Sequence(*rocket, PropertyId::Opacity, Opacity(0.f),
                 {{Opacity(1.f), kJump, kLinear}, {Opacity(1.f), kFlight - kJump, kLinear}, {Opacity(0.f), kJump, kLinear}}, kCharge - kJump);
        return kReturn + 0.45f;
    }
}
