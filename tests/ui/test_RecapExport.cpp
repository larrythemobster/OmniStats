#include "RmlUiControllerStateFixture.hpp"
#include "ui/rml/backend/RecapExport.hpp"
#include "ui/rml/backend/RmlRenderInterfaceD3D11.hpp"

namespace {
    class RecapExportTest : public RmlUiControllerStateTest {
      protected:
        WarpDevice warp;
        std::unique_ptr<RmlUiController> controller;
        Rml::ElementDocument* insights = nullptr;
        Rml::Element* card = nullptr;
        Rml::Element* body = nullptr;
        const std::filesystem::path path = std::filesystem::temp_directory_path() /
                                           ("omnistats-recap-export-" + std::to_string(GetCurrentProcessId()) + ".png");

        void SetUp() override {
            RmlUiControllerStateTest::SetUp();
            if (!warp.Create(800, 600)) GTEST_SKIP() << "WARP not available.";
            auto state = std::make_shared<UiState>();
            LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
                match.myPrimaryId = kSelfId;
                match.sessionTotals.wins = 2;
                match.sessionTotals.losses = 1;
                match.sessionGamemodes["2v2"] = {2, 1, 3};
                match.lastSessionRecap.valid = true;
                match.lastSessionRecap.account = kSelfId;
                match.lastSessionRecap.endedAtUnix = 1'770'000'000;
                match.lastSessionRecap.totals.wins = 1;
                match.lastSessionRecap.totals.losses = 4;
            });
            controller = std::make_unique<RmlUiController>(state, nullptr);
            ASSERT_TRUE(controller->Initialize(nullptr, warp.device.Get(), warp.context.Get(), 800, 600, 1.5f));
            controller->Update(Config::Read(), false);
            ShowRecap(*controller);
            controller->Render();
            insights = InsightsDocument(*controller);
            ASSERT_NE(insights, nullptr);
            auto* compare = insights->QuerySelector("[data-action='recap-compare']");
            ASSERT_NE(compare, nullptr);
            Click(*controller, compare);
            controller->Render();
            ASSERT_TRUE(InsightsModel(*controller).IsComparingWithPrevious());
            card = insights->GetElementById("recap-card");
            ASSERT_NE(card, nullptr);
            body = card->Closest(".view-body");
            ASSERT_NE(body, nullptr);
            std::filesystem::remove(path);
        }

        void TearDown() override {
            controller.reset();
            std::filesystem::remove(path);
            RmlUiControllerStateTest::TearDown();
        }

        void ExportAndCheckState(bool expectSuccess) {
            auto* context = RmlContext(*controller);
            auto* button = insights->QuerySelector("[data-action='recap-export']");
            ASSERT_NE(button, nullptr);
            ASSERT_TRUE(button->Focus(true));
            controller->Render();
            body->SetScrollTop(body->GetScrollHeight());
            const float top = body->GetScrollTop();
            ASSERT_GT(top, 0);
            const auto offset = card->GetAbsoluteOffset(Rml::BoxArea::Border);
            ASSERT_LT(offset.y, 0);
            const auto dimensions = context->GetDimensions();
            const auto density = context->GetDensityIndependentPixelRatio();
            const auto size = card->GetBox().GetSize(Rml::BoxArea::Border);
            const D3D11_VIEWPORT viewport{7, 11, 511, 283, 0, 1};
            warp.context->RSSetViewports(1, &viewport);

            auto* renderer = static_cast<RmlRenderInterfaceD3D11*>(Rml::GetRenderInterface());
            ASSERT_NE(renderer, nullptr);
            std::string error;
            const bool saved = RecapExport::Save(*context, *renderer, *insights, warp.context.Get(), path.wstring(), error);
            EXPECT_EQ(saved, expectSuccess) << error;
            if (!expectSuccess) EXPECT_FALSE(error.empty());
            EXPECT_EQ(context->GetDimensions(), dimensions);
            EXPECT_EQ(context->GetDensityIndependentPixelRatio(), density);
            EXPECT_EQ(context->GetFocusElement(), button);
            EXPECT_TRUE(Document(*controller)->IsVisible());
            EXPECT_FALSE(insights->IsClassSet("recap-export"));
            EXPECT_TRUE(InsightsModel(*controller).IsComparingWithPrevious());
            EXPECT_EQ(body->GetScrollTop(), top);
            EXPECT_EQ(card->GetAbsoluteOffset(Rml::BoxArea::Border), offset);
            EXPECT_EQ(card->GetBox().GetSize(Rml::BoxArea::Border), size);
            Microsoft::WRL::ComPtr<ID3D11RenderTargetView> target;
            warp.context->OMGetRenderTargets(1, &target, nullptr);
            EXPECT_EQ(target.Get(), warp.target.Get());
            UINT count = 1;
            D3D11_VIEWPORT restored{};
            warp.context->RSGetViewports(&count, &restored);
            EXPECT_EQ(restored.TopLeftX, viewport.TopLeftX);
            EXPECT_EQ(restored.TopLeftY, viewport.TopLeftY);
            EXPECT_EQ(restored.Width, viewport.Width);
            EXPECT_EQ(restored.Height, viewport.Height);
        }
    };

    TEST_F(RecapExportTest, FullPngIncludesHeaderAndComparisonFromNarrowScrolledView) {
        // Mark the two ends of the real card so a clipped or padded screenshot cannot pass on dimensions alone.
        Rml::ElementList rows;
        card->QuerySelectorAll(rows, ".recap-compare-row");
        ASSERT_FALSE(rows.empty());
        ASSERT_TRUE(card->SetProperty("border-top", "4dp #00ff99"));
        ASSERT_TRUE(rows.back()->SetProperty("background-color", "#ff00cc"));
        ASSERT_NO_FATAL_FAILURE(ExportAndCheckState(true));
        UINT width = 0, height = 0;
        const auto pixels = DecodePngBgra(path, width, height);
        ASSERT_FALSE(pixels.empty());
        ASSERT_EQ(width, 1200u);
        ASSERT_GT(height, 4u);
        EXPECT_EQ(pixels[3], 0);
        EXPECT_EQ(pixels.back(), 0);
        const size_t header = (width + width / 2) * 4;
        EXPECT_EQ(pixels[header], 0x99);
        EXPECT_EQ(pixels[header + 1], 0xff);
        EXPECT_EQ(pixels[header + 2], 0);
        size_t comparisonPixels = 0;
        for (size_t i = static_cast<size_t>(height / 2) * width * 4; i < pixels.size(); i += 4) {
            if (pixels[i] == 0xcc && pixels[i + 1] == 0 && pixels[i + 2] == 0xff) ++comparisonPixels;
        }
        EXPECT_GT(comparisonPixels, width);
    }

    TEST_F(RecapExportTest, OversizeCardRestoresViewInsteadOfSavingPartialPng) {
        ASSERT_TRUE(card->SetProperty("min-height", "20000dp"));
        ASSERT_NO_FATAL_FAILURE(ExportAndCheckState(false));
        EXPECT_FALSE(std::filesystem::exists(path));
    }
}
