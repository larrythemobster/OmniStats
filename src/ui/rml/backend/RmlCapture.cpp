#include "ui/rml/backend/RmlCapture.hpp"

#include <knownfolders.h>
#include <objidl.h>
#include <shlobj.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>

using Microsoft::WRL::ComPtr;

namespace {
    bool IsBgra(DXGI_FORMAT format) {
        return format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
               format == DXGI_FORMAT_B8G8R8A8_TYPELESS;
    }

    bool IsRgba(DXGI_FORMAT format) {
        return format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
               format == DXGI_FORMAT_R8G8B8A8_TYPELESS;
    }

    bool EncodePng(const RmlCapture::Image& image, std::vector<unsigned char>& png, std::string& error) {
        const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        const bool mustUninit = init == S_OK || init == S_FALSE;
        bool ok = false;
        {
            ComPtr<IWICImagingFactory> factory;
            ComPtr<IStream> stream;
            ComPtr<IWICBitmapEncoder> encoder;
            ComPtr<IWICBitmapFrameEncode> frame;
            WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
            STATSTG stat{};
            if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) {
                error = "Windows Imaging Component is unavailable.";
            } else if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))) {
                error = "Could not allocate the image.";
            } else if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
                       FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
                       FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)) ||
                       FAILED(frame->SetSize(image.width, image.height)) || FAILED(frame->SetPixelFormat(&format)) ||
                       format != GUID_WICPixelFormat32bppBGRA) {
                error = "Could not start the PNG encoder.";
            } else if (FAILED(frame->WritePixels(image.height, image.width * 4, static_cast<UINT>(image.bgra.size()),
                                                 const_cast<BYTE*>(image.bgra.data()))) ||
                       FAILED(frame->Commit()) || FAILED(encoder->Commit()) || FAILED(stream->Stat(&stat, STATFLAG_NONAME))) {
                error = "Could not write the PNG.";
            } else {
                png.resize(static_cast<size_t>(stat.cbSize.QuadPart));
                ULONG read = 0;
                const LARGE_INTEGER start{};
                ok = SUCCEEDED(stream->Seek(start, STREAM_SEEK_SET, nullptr)) &&
                     SUCCEEDED(stream->Read(png.data(), static_cast<ULONG>(png.size()), &read)) && read == png.size();
                if (!ok) error = "Could not write the PNG.";
            }
        }
        if (mustUninit) CoUninitialize();
        return ok;
    }

    HGLOBAL GlobalCopy(const void* header, size_t headerSize, const void* data, size_t size) {
        HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, headerSize + size);
        if (!memory) return nullptr;
        auto* bytes = static_cast<unsigned char*>(GlobalLock(memory));
        if (!bytes) {
            GlobalFree(memory);
            return nullptr;
        }
        if (headerSize) std::memcpy(bytes, header, headerSize);
        std::memcpy(bytes + headerSize, data, size);
        GlobalUnlock(memory);
        return memory;
    }

    bool SetClipboardMemory(UINT format, HGLOBAL memory) {
        if (!memory) return false;
        if (SetClipboardData(format, memory)) return true;
        GlobalFree(memory);
        return false;
    }
}

namespace RmlCapture {
    bool ReadBoundRenderTargetRegion(ID3D11DeviceContext* context, int x, int y, int width, int height,
                                     float cornerRadius, Image& image, std::string& error) {
        if (!context) {
            error = "No render context.";
            return false;
        }
        ComPtr<ID3D11RenderTargetView> rtv;
        context->OMGetRenderTargets(1, &rtv, nullptr);
        if (!rtv) {
            error = "No render target is bound.";
            return false;
        }
        ComPtr<ID3D11Resource> resource;
        rtv->GetResource(&resource);
        ComPtr<ID3D11Texture2D> source;
        if (FAILED(resource.As(&source))) {
            error = "The render target is not a 2D texture.";
            return false;
        }

        D3D11_TEXTURE2D_DESC desc{};
        source->GetDesc(&desc);
        if (!IsBgra(desc.Format) && !IsRgba(desc.Format)) {
            error = "Unsupported render target format.";
            return false;
        }
        const int left = std::clamp(x, 0, static_cast<int>(desc.Width));
        const int top = std::clamp(y, 0, static_cast<int>(desc.Height));
        const int right = std::clamp(x + width, left, static_cast<int>(desc.Width));
        const int bottom = std::clamp(y + height, top, static_cast<int>(desc.Height));
        if (right <= left || bottom <= top) {
            error = "The capture area is empty.";
            return false;
        }

        ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        ComPtr<ID3D11Texture2D> resolved = source;
        if (desc.SampleDesc.Count > 1) {
            D3D11_TEXTURE2D_DESC resolveDesc = desc;
            resolveDesc.SampleDesc = {1, 0};
            resolveDesc.BindFlags = 0;
            resolveDesc.MiscFlags = 0;
            if (FAILED(device->CreateTexture2D(&resolveDesc, nullptr, &resolved))) {
                error = "Could not resolve the render target.";
                return false;
            }
            context->ResolveSubresource(resolved.Get(), 0, source.Get(), 0, desc.Format);
        }

        D3D11_TEXTURE2D_DESC stagingDesc{};
        stagingDesc.Width = static_cast<UINT>(right - left);
        stagingDesc.Height = static_cast<UINT>(bottom - top);
        stagingDesc.MipLevels = 1;
        stagingDesc.ArraySize = 1;
        stagingDesc.Format = desc.Format;
        stagingDesc.SampleDesc = {1, 0};
        stagingDesc.Usage = D3D11_USAGE_STAGING;
        stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        if (FAILED(device->CreateTexture2D(&stagingDesc, nullptr, &staging))) {
            error = "Could not allocate a readback texture.";
            return false;
        }
        const D3D11_BOX box{static_cast<UINT>(left), static_cast<UINT>(top), 0, static_cast<UINT>(right), static_cast<UINT>(bottom), 1};
        context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, resolved.Get(), 0, &box);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            error = "Could not read the render target.";
            return false;
        }
        const UINT outWidth = stagingDesc.Width;
        const UINT outHeight = stagingDesc.Height;
        image.width = outWidth;
        image.height = outHeight;
        image.bgra.assign(static_cast<size_t>(outWidth) * outHeight * 4, 0);
        const bool rgba = IsRgba(desc.Format);
        const float radius = std::clamp(cornerRadius, 0.0f, static_cast<float>(std::min(outWidth, outHeight)) * 0.5f);
        const auto coverage = [&](UINT col, UINT row) {
            if (radius <= 0.0f) return 1.0f;
            const float px = static_cast<float>(col) + 0.5f;
            const float py = static_cast<float>(row) + 0.5f;
            const float cx = std::clamp(px, radius, static_cast<float>(outWidth) - radius);
            const float cy = std::clamp(py, radius, static_cast<float>(outHeight) - radius);
            const float distance = std::hypot(px - cx, py - cy);
            return std::clamp(radius - distance + 0.5f, 0.0f, 1.0f);
        };
        for (UINT row = 0; row < outHeight; ++row) {
            const auto* src = static_cast<const unsigned char*>(mapped.pData) + static_cast<size_t>(row) * mapped.RowPitch;
            unsigned char* dst = image.bgra.data() + static_cast<size_t>(row) * outWidth * 4;
            for (UINT col = 0; col < outWidth; ++col, src += 4, dst += 4) {
                const unsigned char alpha = src[3];
                const auto straight = [alpha](unsigned char channel) -> unsigned char {
                    return alpha == 0 ? static_cast<unsigned char>(0) : static_cast<unsigned char>(std::min(255, channel * 255 / alpha));
                };
                dst[0] = straight(rgba ? src[2] : src[0]);
                dst[1] = straight(src[1]);
                dst[2] = straight(rgba ? src[0] : src[2]);
                dst[3] = static_cast<unsigned char>(std::lround(alpha * coverage(col, row)));
            }
        }
        context->Unmap(staging.Get(), 0);
        return true;
    }

    bool SavePng(const Image& image, const std::wstring& path, std::string& error) {
        std::vector<unsigned char> png;
        if (!EncodePng(image, png, error)) return false;
        std::ofstream file(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
        if (!file) {
            error = "Could not create the image file.";
            return false;
        }
        if (!file.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()))) {
            error = "Could not write the PNG.";
            return false;
        }
        return true;
    }

    bool SaveBoundRenderTargetRegion(ID3D11DeviceContext* context, int x, int y, int width, int height,
                                     float cornerRadius, const std::wstring& path, std::string& error) {
        Image image;
        return ReadBoundRenderTargetRegion(context, x, y, width, height, cornerRadius, image, error) && SavePng(image, path, error);
    }

    bool CopyToClipboard(HWND window, const Image& image, std::string& error) {
        // Without an owner window, EmptyClipboard succeeds but SetClipboardData fails.
        if (!window) {
            error = "No window to own the clipboard.";
            return false;
        }
        std::vector<unsigned char> png;
        if (!EncodePng(image, png, error)) return false;

        BITMAPV5HEADER header{};
        header.bV5Size = sizeof(header);
        header.bV5Width = static_cast<LONG>(image.width);
        header.bV5Height = static_cast<LONG>(image.height);
        header.bV5Planes = 1;
        header.bV5BitCount = 32;
        header.bV5Compression = BI_BITFIELDS;
        header.bV5SizeImage = static_cast<DWORD>(image.bgra.size());
        header.bV5RedMask = 0x00FF0000;
        header.bV5GreenMask = 0x0000FF00;
        header.bV5BlueMask = 0x000000FF;
        header.bV5AlphaMask = 0xFF000000;
        header.bV5CSType = LCS_sRGB;
        header.bV5Intent = LCS_GM_IMAGES;
        // A positive DIB height means bottom-up rows.
        std::vector<unsigned char> bottomUp(image.bgra.size());
        const size_t stride = static_cast<size_t>(image.width) * 4;
        for (UINT row = 0; row < image.height; ++row)
            std::memcpy(bottomUp.data() + (image.height - 1 - row) * stride, image.bgra.data() + row * stride, stride);

        if (!OpenClipboard(window)) {
            error = "Another app is using the clipboard.";
            return false;
        }
        const UINT pngFormat = RegisterClipboardFormatW(L"PNG");
        const bool accepted = pngFormat && EmptyClipboard() &&
                              SetClipboardMemory(pngFormat, GlobalCopy(nullptr, 0, png.data(), png.size())) &&
                              SetClipboardMemory(CF_DIBV5, GlobalCopy(&header, sizeof(header), bottomUp.data(), bottomUp.size()));
        const bool closed = CloseClipboard() != FALSE;
        if (!accepted || !closed) error = "Could not put the image on the clipboard.";
        return accepted && closed;
    }

    std::wstring NewPicturePath(const wchar_t* prefix) {
        std::filesystem::path folder;
        PWSTR pictures = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &pictures)) && pictures) {
            folder = pictures;
            CoTaskMemFree(pictures);
        } else {
            folder = std::filesystem::temp_directory_path();
        }
        folder /= L"OmniStats";
        std::error_code ec;
        std::filesystem::create_directories(folder, ec);

        const std::time_t now = std::time(nullptr);
        std::tm local{};
        localtime_s(&local, &now);
        wchar_t stamp[32]{};
        std::wcsftime(stamp, 32, L"%Y%m%d-%H%M%S", &local);
        return (folder / (std::wstring(prefix) + L"-" + stamp + L".png")).wstring();
    }
}
