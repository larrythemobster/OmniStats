#include "ui/rml/backend/RecapExport.hpp"

#include "ui/rml/backend/RmlCapture.hpp"
#include "ui/rml/backend/RmlRenderInterfaceD3D11.hpp"
#include "ui/rml/controller/UiMotion.hpp"
#include "ui/rml/widgets/RmlMmrGraphLines.hpp"

#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Property.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include <cmath>
#include <optional>
#include <vector>

namespace {
    using Microsoft::WRL::ComPtr;
    constexpr int ExportWidth = 1200;

    struct ExportLayout {
        Rml::Context& context;
        Rml::ElementDocument& insights;
        const Rml::Vector2i dimensions = context.GetDimensions();
        const float density = context.GetDensityIndependentPixelRatio();
        Rml::Element* const focus = context.GetFocusElement();
        const bool focusVisible = focus && focus->IsPseudoClassSet("focus-visible");
        const bool exporting = insights.IsClassSet("recap-export");

        struct Scroll {
            Rml::Element* element;
            float left, top;
        };
        struct HiddenDocument {
            Rml::ElementDocument* document;
            std::optional<Rml::Property> visibility;
        };
        std::vector<Scroll> scrolled;
        std::vector<HiddenDocument> hidden;

        void RememberScroll(Rml::Element& element) {
            const float left = element.GetScrollLeft(), top = element.GetScrollTop();
            if (left || top) scrolled.push_back({&element, left, top});
            for (int i = 0; i < element.GetNumChildren(); ++i)
                RememberScroll(*element.GetChild(i));
        }

        void Apply(int maxHeight) {
            RememberScroll(insights);
            // Context::Render draws the entire stack. Don't use Hide/Show, which change focus history and stacking order.
            for (int i = 0; i < context.GetNumDocuments(); ++i) {
                auto* doc = context.GetDocument(i);
                if (doc == &insights || !doc->IsVisible()) continue;
                const auto& properties = doc->GetLocalStyleProperties();
                const auto it = properties.find(Rml::PropertyId::Visibility);
                hidden.push_back({doc, it == properties.end() ? std::nullopt : std::optional(it->second)});
                doc->SetProperty(Rml::PropertyId::Visibility, Rml::Property(Rml::Style::Visibility::Hidden));
                doc->UpdateDocument();
            }

            // Lay out only Insights. Context::Update would hit-test the pointer at the new dimensions,
            // process scrolling, and potentially replace the selected game with a hover preview.
            insights.SetClass("window-entering", false);
            insights.SetClass("recap-export", true);
            context.SetDensityIndependentPixelRatio(1.0f);
            context.SetDimensions({ExportWidth, maxHeight});
            insights.UpdateDocument();
        }

        ~ExportLayout() {
            insights.SetClass("recap-export", exporting);
            context.SetDimensions(dimensions);
            context.SetDensityIndependentPixelRatio(density);
            insights.UpdateDocument();
            for (const auto& [doc, visibility] : hidden) {
                if (visibility)
                    doc->SetProperty(Rml::PropertyId::Visibility, *visibility);
                else
                    doc->RemoveProperty(Rml::PropertyId::Visibility);
                doc->UpdateDocument();
            }
            if (focus && focus != context.GetFocusElement()) focus->Focus(focusVisible);
            for (const auto& [element, left, top] : scrolled) {
                element->SetScrollLeft(left);
                element->SetScrollTop(top);
            }
        }
    };

    struct ExportFrame {
        ID3D11DeviceContext1& deviceContext;
        RmlRenderInterfaceD3D11& renderer;
        Rml::Vector2i dimensions;
        ComPtr<ID3DDeviceContextState> previous;

        ~ExportFrame() {
            renderer.EndFrame();
            renderer.SetViewport(dimensions.x, dimensions.y);
            deviceContext.SwapDeviceContextState(previous.Get(), nullptr);
        }
    };

    bool Capture(Rml::Context& context, RmlRenderInterfaceD3D11& renderer, Rml::ElementDocument& insights,
                 ID3D11DeviceContext* deviceContext, RmlCapture::Image& image, std::string& error) {
        auto* card = insights.GetElementById("recap-card");
        if (!card || !card->IsVisible(true)) {
            error = "The recap is not visible.";
            return false;
        }
        ComPtr<ID3D11Device> device;
        if (deviceContext) deviceContext->GetDevice(&device);
        ComPtr<ID3D11Device1> device1;
        ComPtr<ID3D11DeviceContext1> immediate;
        if (!device || FAILED(device.As(&device1)) || FAILED(deviceContext->QueryInterface(IID_PPV_ARGS(&immediate)))) {
            error = "The Direct3D render context is unavailable.";
            return false;
        }

        const D3D_FEATURE_LEVEL feature = device->GetFeatureLevel();
        const int maxHeight = feature >= D3D_FEATURE_LEVEL_11_0 ? D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION : 8192;
        ExportLayout layout{context, insights};
        UiMotion::Finish(insights);
        ResetRecapPlotMotion(*card);
        layout.Apply(maxHeight);
        const auto origin = card->GetAbsoluteOffset(Rml::BoxArea::Border);
        const auto size = card->GetBox().GetSize(Rml::BoxArea::Border);
        if (!card->IsVisible(true) || !(size.x > 0 && size.y > 0 && origin.x >= 0 && origin.y >= 0 &&
                                        origin.x + size.x <= ExportWidth && origin.y + size.y <= maxHeight)) {
            error = "The full recap does not fit the export area.";
            return false;
        }
        const int left = static_cast<int>(std::floor(origin.x));
        const int top = static_cast<int>(std::floor(origin.y));
        const int right = static_cast<int>(std::ceil(origin.x + size.x));
        const int bottom = static_cast<int>(std::ceil(origin.y + size.y));

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(right);
        desc.Height = static_cast<UINT>(bottom);
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11RenderTargetView> target;
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture)) ||
            FAILED(device->CreateRenderTargetView(texture.Get(), nullptr, &target))) {
            error = "Could not allocate the recap render target.";
            return false;
        }

        // Swap the whole pipeline, including shaders, scissor rectangles, viewports, and the window's render target.
        ComPtr<ID3DDeviceContextState> state;
        if (FAILED(device1->CreateDeviceContextState(0, &feature, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, &state))) {
            error = "Could not isolate the recap render state.";
            return false;
        }
        ExportFrame frame{*immediate.Get(), renderer, layout.dimensions};
        immediate->SwapDeviceContextState(state.Get(), &frame.previous);
        immediate->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
        constexpr float transparent[4]{};
        immediate->ClearRenderTargetView(target.Get(), transparent);
        renderer.SetViewport(right, bottom);
        renderer.BeginFrame();
        if (!context.Render()) {
            error = "Could not render the recap.";
            return false;
        }
        return RmlCapture::ReadBoundRenderTargetRegion(immediate.Get(), left, top, right - left, bottom - top,
                                                       card->GetComputedValues().border_top_left_radius(), image, error);
    }
}

bool RecapExport::Save(Rml::Context& context, RmlRenderInterfaceD3D11& renderer, Rml::ElementDocument& insights,
                       ID3D11DeviceContext* deviceContext, const std::wstring& path, std::string& error) {
    RmlCapture::Image image;
    return Capture(context, renderer, insights, deviceContext, image, error) && RmlCapture::SavePng(image, path, error);
}
