#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <span>

#include "ui/WrappedCardImage.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"

namespace {
    namespace Wrapped = OmniStats::SeasonWrapped;

    Wrapped::Payload Sample() {
        Wrapped::Payload payload;
        payload.season = 24;
        payload.name = "JustOneMore";
        payload.matches = 412;
        payload.hours = 38.6;
        payload.wins = 231;
        payload.losses = 181;
        payload.winStreak = 12;
        payload.playlists = {{"2v2", 1356, "Champion III Div II"}, {"3v3", 1168, "Champion I Div IV"}, {"1v1", 876, "Diamond I Div I"}};
        payload.teammate = Wrapped::Teammate{"LastGameIPromise", 107, 172};
        payload.goals = 534;
        payload.saves = 429;
        payload.fastestGoal = 142.3;
        payload.style = Wrapped::Style::BallChaser;
        return payload;
    }

    uint32_t PixelAt(const RmlCapture::Image& image, unsigned x, unsigned y) {
        const auto* p = image.bgra.data() + (static_cast<size_t>(y) * image.width + x) * 4;
        return (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[1]) << 8) | p[0];
    }

    TEST(WrappedCardImage, AnonymousPixelsDoNotDependOnEitherName) {
        const auto resource = RmlUiDetail::EmbeddedResource("FONT_DISPLAY_REGULAR");
        const std::span<const unsigned char> font(resource.data(), resource.size());
        auto payload = Sample();
        RmlCapture::Image anonymous, other;
        std::string error;
        ASSERT_TRUE(WrappedCardImage::Render(payload, font, false, anonymous, error)) << error;
        payload.name = "Player";
        payload.teammate->name = "Teammate";
        ASSERT_TRUE(WrappedCardImage::Render(payload, font, false, other, error, /*hideNames=*/false)) << error;
        EXPECT_TRUE(anonymous.bgra == other.bgra);
        ASSERT_TRUE(WrappedCardImage::Render(Sample(), font, false, other, error, /*hideNames=*/false)) << error;
        EXPECT_FALSE(anonymous.bgra == other.bgra);
    }

    TEST(WrappedCardImage, DrawsTheShareCardInThePlaystyleTheme) {
        const auto resource = RmlUiDetail::EmbeddedResource("FONT_DISPLAY_REGULAR");
        const std::span<const unsigned char> font(resource.data(), resource.size());
        ASSERT_FALSE(font.empty());
        RmlCapture::Image image;
        std::string error;
        ASSERT_TRUE(WrappedCardImage::Render(Sample(), font, false, image, error)) << error;
        ASSERT_EQ(image.width, WrappedCardImage::kWidth);
        ASSERT_EQ(image.height, WrappedCardImage::kHeight);
        EXPECT_EQ(PixelAt(image, 4, 4), 0x101004u);
        EXPECT_EQ(PixelAt(image, 4, 300), 0xc9c510u);
        EXPECT_EQ(PixelAt(image, 4, 1340), 0x101004u);
        EXPECT_EQ(image.bgra[3], 255);

        if (const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR"); dir && *dir) {
            std::filesystem::create_directories(dir);
            EXPECT_TRUE(RmlCapture::SavePng(image, (std::filesystem::path(dir) / "wrapped-card.png").wstring(), error)) << error;
            auto lonely = Sample();
            lonely.name = std::string(40, 'W');
            lonely.playlists.clear();
            lonely.teammate.reset();
            lonely.fastestGoal.reset();
            lonely.wins = 0;
            lonely.losses = lonely.matches;
            lonely.style = Wrapped::Style::Anchor;
            ASSERT_TRUE(WrappedCardImage::Render(lonely, font, false, image, error, /*hideNames=*/false)) << error;
            EXPECT_TRUE(RmlCapture::SavePng(image, (std::filesystem::path(dir) / "wrapped-card-sparse.png").wstring(), error)) << error;
        }
    }
}
