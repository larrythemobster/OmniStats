#pragma once

#include <d3d11.h>
#include <windows.h>

#include <string>
#include <vector>

namespace RmlCapture {
    // Top-down rows of straight-alpha BGRA pixels.
    struct Image {
        UINT width = 0;
        UINT height = 0;
        std::vector<unsigned char> bgra;
    };

    // Copies a pixel rectangle of the render target currently bound to
    // `context`. Pixels are stored premultiplied, so partially transparent
    // pixels (rounded corners over a transparent overlay) are converted back
    // to straight alpha.
    bool ReadBoundRenderTargetRegion(ID3D11DeviceContext* context, int x, int y, int width, int height,
                                     float cornerRadius, Image& image, std::string& error);
    bool SavePng(const Image& image, const std::wstring& path, std::string& error);
    bool SaveBoundRenderTargetRegion(ID3D11DeviceContext* context, int x, int y, int width, int height,
                                     float cornerRadius, const std::wstring& path, std::string& error);
    // Offers the image as PNG, for apps that keep transparency, and as a DIB.
    bool CopyToClipboard(HWND window, const Image& image, std::string& error);

    // %USERPROFILE%\Pictures\OmniStats\<prefix>-YYYYMMDD-HHMMSS.png, creating the folder.
    std::wstring NewPicturePath(const wchar_t* prefix);
}
