#include "ui/WrappedCardImage.hpp"
#include "utils/DisplayText.hpp"

#include <d2d1.h>
#include <dwrite_3.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <numbers>
#include <optional>
#include <regex>
#include <string_view>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace Wrapped = OmniStats::SeasonWrapped;

namespace {
    constexpr float kLeft = 72.0f;
    constexpr float kRight = 1008.0f;
    constexpr float kBandTop = 236.0f;
    constexpr float kBandBottom = 596.0f;
    constexpr UINT32 kWhite = 0xffffff;

    struct Persona {
        UINT32 band, ink, bg, deep, ring, muted;
        std::array<const wchar_t*, 2> lines;
        const wchar_t* tagline;
    };

    // Indexed by Wrapped::Style, with the colors and copy of the web card.
    constexpr std::array<Persona, 9> kPersonas = {{
        {0x6fda75, 0x051c07, 0x081209, 0x0e1f0f, 0x5bc663, 0xb2c3b2, {L"PAD", L"THIEF"}, L"You took the other team's boost and kept it."},
        {0x71c8ff, 0x00182a, 0x051119, 0x061d2b, 0x31b7fe, 0xadc1cf, {L"AIR", L"DOG"}, L"You spent your season in the air."},
        {0xf7ae0c, 0x221200, 0x150e04, 0x251803, 0xde9d16, 0xc9bca9, {L"BOOST", L"HOARDER"}, L"You sat on full boost and saved it for the right moment."},
        {0xfea47c, 0x280d02, 0x180c06, 0x2a140a, 0xfe8449, 0xcfb8ae, {L"SPEED", L"DEMON"}, L"Supersonic was your cruising speed."},
        {0xbfb1ff, 0x17112a, 0x100d19, 0x1b172c, 0xad98fe, 0xbebbd0, {L"WALL", L"CRAWLER"}, L"You treated the walls like a second floor."},
        {0xff93e1, 0x240c1e, 0x160b13, 0x261321, 0xed7cd0, 0xcbb7c4, {L"DEMO", L"MACHINE"}, L"If a car got in your way, it got demolished."},
        {0x16d9d4, 0x001d1c, 0x021312, 0x00201f, 0x12c3bf, 0xa9c4c3, {L"ANCHOR", nullptr}, L"You stayed back and kept the ball out of your net."},
        {0xc9c510, 0x181700, 0x101004, 0x1c1c04, 0xb5b100, 0xbfc0aa, {L"BALL", L"CHASER"}, L"Wherever the ball went, you went too."},
        {0xfe9eaa, 0x280b10, 0x190b0c, 0x2a1216, 0xfe7b90, 0xd0b6b8, {L"ALL-", L"ROUNDER"}, L"You did a bit of everything, and none of it badly."},
    }};

    constexpr std::array<std::pair<std::string_view, UINT32>, 8> kRankColors = {{
        {"Supersonic Legend", 0xf4f1ff},
        {"Grand Champion", 0xff6b7d},
        {"Champion", 0xc49bff},
        {"Diamond", 0x6db4ff},
        {"Platinum", 0x72dcd6},
        {"Gold", 0xf4c95d},
        {"Silver", 0xc9d0da},
        {"Bronze", 0xd39a6a},
    }};

    std::wstring Wide(std::string_view text) {
        if (text.empty()) return {};
        const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
        std::wstring wide(static_cast<size_t>(std::max(size, 0)), L'\0');
        if (size > 0) MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), size);
        return wide;
    }

    std::wstring FitText(std::wstring text, size_t max) {
        size_t points = 0;
        size_t cut = 0;
        for (size_t i = 0; i < text.size(); ++i) {
            if (IS_LOW_SURROGATE(text[i])) continue;
            if (++points == max) cut = i;
        }
        if (points <= max) return text;
        text.resize(cut);
        text += L'\u2026';
        return text;
    }

    // en-US grouping with at most one decimal, like Intl.NumberFormat on the web card.
    std::wstring Number(double value) {
        const long long tenths = std::llround(value * 10.0);
        std::wstring text = std::to_wstring(tenths / 10);
        for (int i = static_cast<int>(text.size()) - 3; i > 0; i -= 3)
            text.insert(static_cast<size_t>(i), 1, L',');
        if (tenths % 10) text += L"." + std::to_wstring(tenths % 10);
        return text;
    }

    std::string Tier(const std::string& rank) {
        static const std::regex division(R"(\s+Div(ision)?\s+[IVX]+$)");
        return std::regex_replace(rank, division, "");
    }

    std::optional<UINT32> RankColor(std::string_view tier) {
        for (const auto& [name, color] : kRankColors)
            if (tier.starts_with(name)) return color;
        return std::nullopt;
    }

    enum class Face { Display,
                      Body };
    enum class Anchor { Start,
                        Middle,
                        End };

    struct Span {
        UINT32 start = 0;
        UINT32 length = 0;
        std::optional<UINT32> color;
        DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL;
        float size = 0.0f;
    };

    class Painter {
      public:
        Painter(ID2D1Factory* d2d, ID2D1RenderTarget* target, IDWriteFactory5* dwrite, IDWriteFontCollection1* display)
            : m_d2d(d2d), m_target(target), m_dwrite(dwrite), m_display(display) {}

        bool Ok() const {
            return m_ok;
        }

        ComPtr<ID2D1SolidColorBrush> Brush(UINT32 rgb, float alpha = 1.0f) {
            ComPtr<ID2D1SolidColorBrush> brush;
            if (FAILED(m_target->CreateSolidColorBrush(D2D1::ColorF(rgb, alpha), &brush))) m_ok = false;
            return brush;
        }

        void Fill(const D2D1_RECT_F& rect, UINT32 rgb) {
            if (auto brush = Brush(rgb)) m_target->FillRectangle(rect, brush.Get());
        }

        void Line(float y, UINT32 rgb, float width) {
            if (auto brush = Brush(rgb)) m_target->DrawLine({kLeft, y}, {kRight, y}, brush.Get(), width);
        }

        void Ring(float cx, float cy, float radius, float width, UINT32 rgb, float alpha = 1.0f) {
            if (auto brush = Brush(rgb, alpha)) m_target->DrawEllipse(D2D1::Ellipse({cx, cy}, radius, radius), brush.Get(), width);
        }

        void Disc(float cx, float cy, float radius, UINT32 rgb, float alpha = 1.0f) {
            if (auto brush = Brush(rgb, alpha)) m_target->FillEllipse(D2D1::Ellipse({cx, cy}, radius, radius), brush.Get());
        }

        // Clockwise from 12 o'clock with round caps, like a dashed SVG circle rotated by -90deg.
        void Arc(float cx, float cy, float radius, float width, float fraction, UINT32 rgb) {
            if (fraction >= 1.0f) {
                Ring(cx, cy, radius, width, rgb);
                return;
            }
            if (fraction <= 0.0f) {
                Disc(cx, cy - radius, width / 2.0f, rgb);
                return;
            }
            const float angle = 2.0f * std::numbers::pi_v<float> * fraction;
            ComPtr<ID2D1PathGeometry> path;
            ComPtr<ID2D1GeometrySink> sink;
            ComPtr<ID2D1StrokeStyle> round;
            auto brush = Brush(rgb);
            if (!brush || FAILED(m_d2d->CreatePathGeometry(&path)) || FAILED(path->Open(&sink)) ||
                FAILED(m_d2d->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND),
                                                nullptr, 0, &round))) {
                m_ok = false;
                return;
            }
            sink->BeginFigure({cx, cy - radius}, D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment({cx + radius * std::sin(angle), cy - radius * std::cos(angle)}, {radius, radius}, 0.0f,
                                          D2D1_SWEEP_DIRECTION_CLOCKWISE, fraction > 0.5f ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            if (FAILED(sink->Close())) {
                m_ok = false;
                return;
            }
            m_target->DrawGeometry(path.Get(), brush.Get(), width, round.Get());
        }

        // `baseline` is the y of the text baseline, as in SVG <text>.
        void Text(std::wstring_view text, Face face, float size, UINT32 rgb, float x, float baseline, Anchor anchor = Anchor::Start,
                  DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL, std::initializer_list<Span> spans = {}) {
            auto layout = Layout(text, face, size, weight);
            auto brush = Brush(rgb);
            if (!layout || !brush) return;
            std::vector<ComPtr<ID2D1SolidColorBrush>> spanBrushes;
            for (const auto& span : spans) {
                const DWRITE_TEXT_RANGE range{span.start, span.length};
                layout->SetFontWeight(span.weight, range);
                if (span.size > 0.0f) layout->SetFontSize(span.size, range);
                if (span.color) {
                    auto spanBrush = Brush(*span.color);
                    if (!spanBrush) return;
                    layout->SetDrawingEffect(spanBrush.Get(), range);
                    spanBrushes.push_back(std::move(spanBrush));
                }
            }
            DWRITE_TEXT_METRICS metrics{};
            DWRITE_LINE_METRICS line{};
            UINT32 lines = 0;
            if (FAILED(layout->GetMetrics(&metrics)) || FAILED(layout->GetLineMetrics(&line, 1, &lines))) {
                m_ok = false;
                return;
            }
            const float width = metrics.widthIncludingTrailingWhitespace;
            const float left = anchor == Anchor::Start ? x : anchor == Anchor::Middle ? x - width / 2.0f
                                                                                      : x - width;
            m_target->DrawTextLayout({left, baseline - line.baseline}, layout.Get(), brush.Get());
        }

        // The largest whole font size up to `max` at which `text` fits in `room`.
        float FitSize(std::wstring_view text, float max, float room) {
            constexpr float kProbe = 100.0f;
            auto layout = Layout(text, Face::Display, kProbe, DWRITE_FONT_WEIGHT_NORMAL);
            DWRITE_TEXT_METRICS metrics{};
            if (!layout || FAILED(layout->GetMetrics(&metrics)) || metrics.widthIncludingTrailingWhitespace <= 0.0f) return max;
            return std::min(max, std::floor(room * kProbe / metrics.widthIncludingTrailingWhitespace));
        }

      private:
        ComPtr<IDWriteTextLayout> Layout(std::wstring_view text, Face face, float size, DWRITE_FONT_WEIGHT weight) {
            const bool display = face == Face::Display;
            ComPtr<IDWriteTextFormat> format;
            ComPtr<IDWriteTextLayout> layout;
            if (FAILED(m_dwrite->CreateTextFormat(display ? L"Russo One" : L"Segoe UI", display ? m_display : nullptr, weight,
                                                  DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &format)) ||
                FAILED(format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP)) ||
                FAILED(m_dwrite->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()), format.Get(), 4096.0f, 1024.0f, &layout))) {
                m_ok = false;
                return nullptr;
            }
            return layout;
        }

        ID2D1Factory* m_d2d;
        ID2D1RenderTarget* m_target;
        IDWriteFactory5* m_dwrite;
        IDWriteFontCollection1* m_display;
        bool m_ok = true;
    };

    void DrawCard(Painter& paint, const Wrapped::Payload& data, bool imperial, bool hideNames) {
        const auto& persona = kPersonas[static_cast<size_t>(data.style)];
        const UINT32 muted = persona.muted;
        paint.Fill(D2D1::RectF(0, 0, WrappedCardImage::kWidth, WrappedCardImage::kHeight), persona.bg);

        paint.Text(L"Season " + std::to_wstring(data.season) + L" Wrapped", Face::Display, 30, persona.ring, kLeft, 106);
        paint.Text(L"omnistats.org", Face::Body, 24, muted, kRight, 104, Anchor::End);
        const auto names = data.NamesForShare(hideNames);
        const auto player = FitText(Wide(names.player), 34);
        paint.Text(player, Face::Display, paint.FitSize(player, 68, kRight - kLeft), kWhite, kLeft, 200);

        paint.Fill(D2D1::RectF(0, kBandTop, WrappedCardImage::kWidth, kBandBottom), persona.band);
        const float bandMiddle = (kBandTop + kBandBottom) / 2.0f;
        constexpr float kInkAlpha = 0.09f;
        paint.Ring(905, bandMiddle, 300, 44, persona.ink, kInkAlpha);
        paint.Ring(905, bandMiddle, 190, 44, persona.ink, kInkAlpha);
        paint.Disc(905, bandMiddle, 84, persona.ink, kInkAlpha);

        std::vector<std::wstring_view> lines;
        for (const auto* line : persona.lines)
            if (line) lines.emplace_back(line);
        float personaSize = 140;
        for (const auto line : lines)
            personaSize = std::min(personaSize, paint.FitSize(line, 140, 880));
        const float first = 28 + personaSize * 0.72f;
        const float step = personaSize * 0.9f;
        const float tag = first + step * static_cast<float>(lines.size() - 1) + 54;
        const float shift = kBandTop + (kBandBottom - kBandTop - (tag + 8 + 19)) / 2 + 19;
        paint.Text(L"Your playstyle", Face::Body, 26, persona.ink, kLeft, shift, Anchor::Start, DWRITE_FONT_WEIGHT_BOLD);
        for (size_t i = 0; i < lines.size(); ++i)
            paint.Text(lines[i], Face::Display, personaSize, persona.ink, kLeft - 4, shift + first + step * static_cast<float>(i));
        paint.Text(persona.tagline, Face::Body, 30, persona.ink, kLeft, shift + tag, Anchor::Start, DWRITE_FONT_WEIGHT_SEMI_BOLD);

        const float fraction = static_cast<float>(data.wins) / static_cast<float>(data.matches);
        paint.Ring(216, 786, 124, 26, persona.deep);
        paint.Arc(216, 786, 124, 26, fraction, persona.ring);
        const auto rate = std::to_wstring(std::lround(100.0 * data.wins / data.matches));
        paint.Text(rate + L"%", Face::Display, 72, kWhite, 216, 806, Anchor::Middle, DWRITE_FONT_WEIGHT_NORMAL,
                   {{.start = static_cast<UINT32>(rate.size()), .length = 1, .size = 40}});
        paint.Text(L"win rate", Face::Body, 22, muted, 216, 846, Anchor::Middle);
        const auto wins = Number(data.wins);
        const auto losses = Number(data.losses);
        const std::wstring record = wins + L" W \u00b7 " + losses + L" L";
        paint.Text(record, Face::Body, 26, muted, 216, 972, Anchor::Middle, DWRITE_FONT_WEIGHT_NORMAL,
                   {{.start = 0, .length = static_cast<UINT32>(wins.size()), .color = kWhite, .weight = DWRITE_FONT_WEIGHT_BOLD},
                    {.start = static_cast<UINT32>(wins.size() + 5), .length = static_cast<UINT32>(losses.size()), .color = kWhite, .weight = DWRITE_FONT_WEIGHT_BOLD}});

        paint.Text(L"Peak ranks", Face::Body, 24, muted, 420, 670, Anchor::Start, DWRITE_FONT_WEIGHT_BOLD);
        if (data.playlists.empty()) paint.Text(L"No ranked peaks this season.", Face::Body, 26, muted, 420, 722);
        for (size_t i = 0; i < data.playlists.size(); ++i) {
            const auto& row = data.playlists[i];
            const float y = 722 + 76 * static_cast<float>(i);
            const bool peaked = row.peakMmr > 0;
            const auto tier = peaked ? Tier(row.rank) : std::string{};
            paint.Text(peaked ? FitText(Wide(tier), 20) : L"No rank recorded", Face::Display, 32,
                       peaked ? RankColor(tier).value_or(kWhite) : muted, 420, y);
            if (peaked) paint.Text(Number(row.peakMmr), Face::Display, 32, kWhite, kRight, y, Anchor::End);
            paint.Text(FitText(Wide(row.name), 24), Face::Body, 22, muted, 420, y + 28);
            if (peaked) paint.Text(L"MMR", Face::Body, 22, muted, kRight, y + 28, Anchor::End);
        }

        paint.Line(1010, persona.deep, 3);
        paint.Line(1222, persona.deep, 3);
        std::vector<std::pair<std::wstring, const wchar_t*>> stats = {
            {Number(data.matches), L"Matches"},
            {Number(data.hours), L"Hours played"},
            {Number(data.winStreak), L"Best win streak"},
            {Number(data.goals), L"Goals"},
            {Number(data.saves), L"Saves"},
        };
        if (data.fastestGoal) {
            const std::string speed = DisplayText::Speed(static_cast<float>(*data.fastestGoal), imperial);
            stats.emplace_back(std::wstring(speed.begin(), speed.end()), L"Highest goal speed");
        }
        for (size_t i = 0; i < stats.size(); ++i) {
            const float x = kLeft + static_cast<float>(i % 3) * 312;
            const float y = i < 3 ? 1068.0f : 1166.0f;
            paint.Text(stats[i].first, Face::Display, 52, kWhite, x, y);
            paint.Text(stats[i].second, Face::Body, 23, muted, x, y + 31);
        }

        if (!data.teammate) {
            paint.Text(L"No regular teammate this season.", Face::Body, 26, muted, kLeft, 1286);
            return;
        }
        const auto& mate = *data.teammate;
        paint.Text(L"Best teammate", Face::Body, 22, muted, kLeft, 1262, Anchor::Start, DWRITE_FONT_WEIGHT_BOLD);
        const auto mateWins = Number(mate.wins);
        const auto mateGames = Number(mate.games);
        const std::wstring together = mateWins + L" wins in " + mateGames + L" games together";
        paint.Text(together, Face::Body, 24, muted, kRight, 1262, Anchor::End, DWRITE_FONT_WEIGHT_NORMAL,
                   {{.start = 0, .length = static_cast<UINT32>(mateWins.size()), .color = kWhite, .weight = DWRITE_FONT_WEIGHT_BOLD},
                    {.start = static_cast<UINT32>(mateWins.size() + 9), .length = static_cast<UINT32>(mateGames.size()), .color = kWhite, .weight = DWRITE_FONT_WEIGHT_BOLD}});
        const auto mateName = FitText(Wide(names.teammate), 24);
        paint.Text(mateName, Face::Display, paint.FitSize(mateName, 40, kRight - kLeft), persona.ring, kLeft, 1306);
    }

    bool DrawToImage(const Wrapped::Payload& data, std::span<const unsigned char> font, bool imperial, RmlCapture::Image& image,
                     std::string& error, bool hideNames) {
        ComPtr<IWICImagingFactory> wic;
        ComPtr<IWICBitmap> bitmap;
        ComPtr<ID2D1Factory> d2d;
        ComPtr<ID2D1RenderTarget> target;
        ComPtr<IDWriteFactory5> dwrite;
        const auto properties = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                                             D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
            FAILED(wic->CreateBitmap(WrappedCardImage::kWidth, WrappedCardImage::kHeight, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bitmap)) ||
            FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf())) ||
            FAILED(d2d->CreateWicBitmapRenderTarget(bitmap.Get(), properties, &target)) ||
            FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_ISOLATED, __uuidof(IDWriteFactory5), reinterpret_cast<IUnknown**>(dwrite.GetAddressOf())))) {
            error = "Direct2D is unavailable.";
            return false;
        }

        ComPtr<IDWriteInMemoryFontFileLoader> loader;
        if (FAILED(dwrite->CreateInMemoryFontFileLoader(&loader)) || FAILED(dwrite->RegisterFontFileLoader(loader.Get()))) {
            error = "Could not load the card font.";
            return false;
        }
        bool drawn = false;
        {
            ComPtr<IDWriteFontFile> file;
            ComPtr<IDWriteFontSetBuilder1> builder;
            ComPtr<IDWriteFontSet> set;
            ComPtr<IDWriteFontCollection1> display;
            if (FAILED(loader->CreateInMemoryFontFileReference(dwrite.Get(), font.data(), static_cast<UINT32>(font.size()), nullptr, &file)) ||
                FAILED(dwrite->CreateFontSetBuilder(&builder)) || FAILED(builder->AddFontFile(file.Get())) ||
                FAILED(builder->CreateFontSet(&set)) || FAILED(dwrite->CreateFontCollectionFromFontSet(set.Get(), &display))) {
                error = "Could not load the card font.";
            } else {
                target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
                target->BeginDraw();
                Painter paint(d2d.Get(), target.Get(), dwrite.Get(), display.Get());
                DrawCard(paint, data, imperial, hideNames);
                drawn = SUCCEEDED(target->EndDraw()) && paint.Ok();
                if (!drawn) error = "Could not draw the card.";
            }
        }
        dwrite->UnregisterFontFileLoader(loader.Get());
        if (!drawn) return false;

        const WICRect rect{0, 0, static_cast<INT>(WrappedCardImage::kWidth), static_cast<INT>(WrappedCardImage::kHeight)};
        ComPtr<IWICBitmapLock> lock;
        UINT stride = 0;
        UINT size = 0;
        BYTE* pixels = nullptr;
        if (FAILED(bitmap->Lock(&rect, WICBitmapLockRead, &lock)) || FAILED(lock->GetStride(&stride)) ||
            FAILED(lock->GetDataPointer(&size, &pixels))) {
            error = "Could not read the card.";
            return false;
        }
        // The card is opaque, so its premultiplied pixels are already straight alpha.
        const size_t row = static_cast<size_t>(WrappedCardImage::kWidth) * 4;
        image.width = WrappedCardImage::kWidth;
        image.height = WrappedCardImage::kHeight;
        image.bgra.resize(row * WrappedCardImage::kHeight);
        for (UINT y = 0; y < WrappedCardImage::kHeight; ++y)
            std::memcpy(image.bgra.data() + y * row, pixels + static_cast<size_t>(y) * stride, row);
        return true;
    }
}

namespace WrappedCardImage {
    bool Render(const Wrapped::Payload& payload, std::span<const unsigned char> displayFont, bool imperial, RmlCapture::Image& image,
                std::string& error, bool hideNames) {
        if (payload.matches <= 0) {
            error = "This season has no games.";
            return false;
        }
        if (displayFont.empty()) {
            error = "Could not load the card font.";
            return false;
        }
        const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        const bool ok = DrawToImage(payload, displayFont, imperial, image, error, hideNames);
        if (init == S_OK || init == S_FALSE) CoUninitialize();
        return ok;
    }
}
