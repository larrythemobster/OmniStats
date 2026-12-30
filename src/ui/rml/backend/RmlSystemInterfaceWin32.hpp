#pragma once

#include <RmlUi/Core/SystemInterface.h>
#include <windows.h>
#include <shellapi.h>

class RmlSystemInterfaceWin32 final : public Rml::SystemInterface {
  public:
    explicit RmlSystemInterfaceWin32(HWND window = nullptr);

    void SetWindow(HWND window) {
        m_window = window;
    }
    HWND Window() const {
        return m_window;
    }
    double GetElapsedTime() override;
    void JoinPath(Rml::String& translatedPath, const Rml::String& documentPath, const Rml::String& path) override;
    void SetMouseCursor(const Rml::String& cursorName) override;
    bool ApplyMouseCursor();
    void LockCursor(const char* cursorName = nullptr);
    void UnlockCursor();
    void BeginCursorUpdate();
    void EndCursorUpdate();
    void SetClipboardText(const Rml::String& text) override;
    [[nodiscard]] bool TrySetClipboardText(const Rml::String& text);
    [[nodiscard]] bool OpenBrowser(const Rml::String& url);
    void GetClipboardText(Rml::String& text) override;
    void ActivateKeyboard(Rml::Vector2f caretPosition, float lineHeight) override;

  private:
    friend class RmlUiControllerStateTest;
    struct ShareApi {
        decltype(&::OpenClipboard) open = ::OpenClipboard;
        decltype(&::EmptyClipboard) empty = ::EmptyClipboard;
        decltype(&::SetClipboardData) set = ::SetClipboardData;
        decltype(&::CloseClipboard) close = ::CloseClipboard;
        decltype(&::ShellExecuteA) launch = ::ShellExecuteA;
    } m_share;
    HWND m_window = nullptr;
    HCURSOR m_mouseCursor = nullptr;
    bool m_cursorLocked = false;
    unsigned int m_cursorUpdateDepth = 0;
    bool m_cursorPending = false;
    LARGE_INTEGER m_start{};
    double m_secondsPerTick = 0.0;
};
